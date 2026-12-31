use std::sync::mpsc::{self, Receiver, Sender};
use std::thread;
use std::time::{Duration, Instant};

use xrdap::raw::transport::Transport;

use crate::hub::{HubClient, RadioManage};
use crate::protocol::SlotInfo;
use crate::scheduler::{FairQueue, TrafficClass};

pub type JobResult<T> = Result<T, String>;
pub type Reply<T> = Sender<JobResult<T>>;

#[derive(Debug)]
pub enum Job {
    Slots(Reply<Vec<SlotInfo>>),
    Forward {
        slot: u8,
        dap: Vec<u8>,
        reply: Reply<Vec<u8>>,
    },
    Uart {
        slot: u8,
        request: Vec<u8>,
        reply: Reply<Vec<u8>>,
    },
    Close {
        slot: u8,
        reply: Reply<()>,
    },
    Manage {
        command: RadioManage,
        reply: Reply<()>,
    },
}

pub fn forward_job(slot: u8, dap: Vec<u8>) -> (Job, Receiver<JobResult<Vec<u8>>>) {
    let (reply, receiver) = mpsc::channel();
    (Job::Forward { slot, dap, reply }, receiver)
}

pub fn uart_job(slot: u8, request: Vec<u8>) -> (Job, Receiver<JobResult<Vec<u8>>>) {
    let (reply, receiver) = mpsc::channel();
    (
        Job::Uart {
            slot,
            request,
            reply,
        },
        receiver,
    )
}

pub fn slots_job() -> (Job, Receiver<JobResult<Vec<SlotInfo>>>) {
    let (reply, receiver) = mpsc::channel();
    (Job::Slots(reply), receiver)
}

pub fn close_job(slot: u8) -> (Job, Receiver<JobResult<()>>) {
    let (reply, receiver) = mpsc::channel();
    (Job::Close { slot, reply }, receiver)
}

pub fn manage_job(command: RadioManage) -> (Job, Receiver<JobResult<()>>) {
    let (reply, receiver) = mpsc::channel();
    (Job::Manage { command, reply }, receiver)
}

pub fn run_core<T: Transport>(
    transport: T,
    receiver: Receiver<Job>,
    interactive_burst: usize,
    pipeline_depth: usize,
    timeout: Duration,
) {
    let mut hub = HubClient::new(transport, timeout);
    let mut queue = FairQueue::new(interactive_burst);
    loop {
        if queue.is_empty() {
            match receiver.recv() {
                Ok(job) => enqueue(&mut queue, job),
                Err(_) => break,
            }
        }
        while queue.len() < 128 {
            match receiver.try_recv() {
                Ok(job) => enqueue(&mut queue, job),
                Err(_) => break,
            }
        }
        let Some(job) = queue.pop() else {
            continue;
        };
        match job {
            Job::Slots(reply) => {
                let _ = reply.send(hub.list_slots().map_err(|error| error.to_string()));
            }
            Job::Forward { slot, dap, reply } => {
                let mut batch = vec![(slot, dap, reply)];
                if pipeline_depth > 1 {
                    // A pipelined TCP client writes several DAP frames back-to-back. Give the
                    // dispatcher a very short coalescing window so the core sees the same burst
                    // while adding only sub-millisecond latency to a lone interactive command.
                    const COALESCE_WINDOW: Duration = Duration::from_micros(250);
                    let deadline = Instant::now() + COALESCE_WINDOW;
                    while batch.len() < pipeline_depth {
                        for job in queue.take_matching(pipeline_depth - batch.len(), |job| {
                            matches!(job, Job::Forward { slot: candidate, .. } if *candidate == slot)
                        }) {
                            if let Job::Forward {
                                slot: candidate,
                                dap,
                                reply,
                            } = job
                            {
                                batch.push((candidate, dap, reply));
                            }
                        }
                        if batch.len() >= pipeline_depth {
                            break;
                        }
                        let Some(remaining) = deadline.checked_duration_since(Instant::now())
                        else {
                            break;
                        };
                        match receiver.recv_timeout(remaining) {
                            Ok(Job::Forward {
                                slot: candidate,
                                dap,
                                reply,
                            }) if candidate == slot => {
                                batch.push((candidate, dap, reply));
                            }
                            Ok(job) => {
                                enqueue(&mut queue, job);
                                break;
                            }
                            Err(_) => break,
                        }
                    }
                }
                if batch.len() == 1 {
                    let (slot, dap, reply) = batch.pop().expect("one DAP job");
                    let _ = reply.send(hub.forward(slot, &dap).map_err(|error| error.to_string()));
                    continue;
                }
                let requests: Vec<(u8, Vec<u8>)> = batch
                    .iter()
                    .map(|(slot, dap, _)| (*slot, dap.clone()))
                    .collect();
                let results = hub.forward_batch(&requests);
                for ((_, _, reply), result) in batch.into_iter().zip(results) {
                    let _ = reply.send(result.map_err(|error| error.to_string()));
                }
            }
            Job::Uart {
                slot,
                request,
                reply,
            } => {
                let _ = reply.send(hub.uart(slot, &request).map_err(|error| error.to_string()));
            }
            Job::Close { slot, reply } => {
                let _ = reply.send(hub.close(slot).map_err(|error| error.to_string()));
            }
            Job::Manage { command, reply } => {
                let _ = reply.send(hub.manage(command).map_err(|error| error.to_string()));
            }
        }
    }
}

fn enqueue(queue: &mut FairQueue<Job>, job: Job) {
    let class = match &job {
        // Keep every DAP request from the same slot in FIFO order. A pipelined batch may mix
        // register and block transfers whose order is part of the SWD stream; UART stays in
        // the lower-priority class and still gets a bounded turn through `interactive_burst`.
        Job::Forward { .. } => TrafficClass::Interactive,
        // UART polls are continuous streams; treating them as bulk lets interactive DAP
        // commands take priority while the fair queue still guarantees progress.
        Job::Uart { .. } => crate::scheduler::TrafficClass::Bulk,
        Job::Slots(_) | Job::Close { .. } | Job::Manage { .. } => {
            crate::scheduler::TrafficClass::Interactive
        }
    };
    queue.push(class, job);
}

pub fn spawn_core<T: Transport + 'static>(
    transport: T,
    interactive_burst: usize,
    pipeline_depth: usize,
    timeout: Duration,
) -> (Sender<Job>, thread::JoinHandle<()>) {
    let (sender, receiver) = mpsc::channel();
    let handle = thread::spawn(move || {
        run_core(
            transport,
            receiver,
            interactive_burst,
            pipeline_depth,
            timeout,
        )
    });
    (sender, handle)
}
