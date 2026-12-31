use std::collections::{HashMap, HashSet, VecDeque};
use std::io;
use std::net::{SocketAddr, TcpListener, TcpStream};
use std::sync::atomic::{AtomicBool, AtomicU64, AtomicUsize, Ordering};
use std::sync::mpsc::{self, Receiver, Sender};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::{Duration, Instant};

use crate::auth::AuthStore;
use crate::core::{close_job, forward_job, manage_job, slots_job, uart_job, Job, JobResult};
use crate::hub::{RadioManage, UART_COMMAND};
use crate::protocol::{
    json_frame, read_frame, write_frame, Frame, FrameType, HelloRequest, HelloResponse,
    LeaseRequest, LeaseResponse, ManageRequest, ManageResponse, PingResponse, ReleaseRequest,
    ReleaseResponse, SlotInfo, SlotsResponse, PROTOCOL_VERSION, UART_STATUS_ERROR, UART_STATUS_OK,
    UART_STATUS_WAIT,
};

#[derive(Default)]
struct SlotActivity {
    dap_in_flight: usize,
    last_dap: Option<Instant>,
}

#[derive(Default)]
struct LeaseTable {
    owners: HashMap<u8, u64>,
    waiters: HashMap<u8, VecDeque<u64>>,
    closing: HashSet<u8>,
}

impl LeaseTable {
    fn existing_lease(&mut self, client_id: u64, slot: u8) -> Option<Result<LeaseOutcome, String>> {
        if self.owners.get(&slot) == Some(&client_id) {
            return Some(Ok(LeaseOutcome::Granted));
        }
        if let Some((&held_slot, _)) = self.owners.iter().find(|(_, owner)| **owner == client_id) {
            if held_slot != slot {
                return Some(Err(format!(
                    "client already holds slot {held_slot}; release it first"
                )));
            }
        }
        let queued = self.waiters.iter().find_map(|(&queued_slot, queue)| {
            queue
                .iter()
                .position(|&owner| owner == client_id)
                .map(|index| (queued_slot, index))
        });
        let (queued_slot, index) = queued?;
        if queued_slot != slot {
            return Some(Err(format!(
                "client is already waiting for slot {queued_slot}; cancel it first"
            )));
        }
        if !self.owners.contains_key(&slot) && !self.closing.contains(&slot) && index == 0 {
            let queue = self
                .waiters
                .get_mut(&slot)
                .expect("queued client has a queue");
            if queue.pop_front() != Some(client_id) {
                return Some(Err("lease queue head changed unexpectedly".into()));
            }
            if queue.is_empty() {
                self.waiters.remove(&slot);
            }
            self.owners.insert(slot, client_id);
            return Some(Ok(LeaseOutcome::Granted));
        }
        Some(Ok(LeaseOutcome::Waiting {
            position: (index + 1) as u32,
        }))
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum LeaseOutcome {
    Granted,
    Waiting { position: u32 },
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum ReleaseOutcome {
    Released,
    Cancelled,
}

const MAX_DAP_IN_FLIGHT_PER_CLIENT: usize = 4;

enum ResponseWork {
    Frame(FrameType, Vec<u8>),
    DapJob {
        slot: u8,
        receiver: Receiver<JobResult<Vec<u8>>>,
    },
}

struct QueuedResponse {
    work: ResponseWork,
    done: Sender<io::Result<()>>,
}

pub struct SharedState {
    pub auth: Mutex<AuthStore>,
    leases: Mutex<LeaseTable>,
    activity: Mutex<HashMap<u8, SlotActivity>>,
    uart_supported: bool,
    core_tx: Sender<Job>,
    next_client_id: AtomicU64,
    active_clients: AtomicUsize,
}

impl SharedState {
    pub fn new(auth: AuthStore, core_tx: Sender<Job>, uart_supported: bool) -> Self {
        Self {
            auth: Mutex::new(auth),
            leases: Mutex::new(LeaseTable::default()),
            activity: Mutex::new(HashMap::new()),
            uart_supported,
            core_tx,
            next_client_id: AtomicU64::new(1),
            active_clients: AtomicUsize::new(0),
        }
    }

    fn dap_started(&self, slot: u8) {
        if let Ok(mut activity) = self.activity.lock() {
            activity.entry(slot).or_default().dap_in_flight += 1;
        }
    }

    fn dap_finished(&self, slot: u8) {
        if let Ok(mut activity) = self.activity.lock() {
            let entry = activity.entry(slot).or_default();
            entry.dap_in_flight = entry.dap_in_flight.saturating_sub(1);
            entry.last_dap = Some(Instant::now());
        }
    }

    fn uart_wait_ms(&self, slot: u8) -> Option<u16> {
        const QUIET_MS: u64 = 120;
        let activity = self.activity.lock().ok()?;
        let entry = activity.get(&slot)?;
        if entry.dap_in_flight > 0 {
            return Some(32);
        }
        let elapsed = entry.last_dap?.elapsed().as_millis() as u64;
        (elapsed < QUIET_MS).then(|| (QUIET_MS - elapsed).clamp(5, QUIET_MS) as u16)
    }

    fn handle_uart(&self, client_id: u64, lease_slot: Option<u8>, payload: &[u8]) -> Vec<u8> {
        let error = |message: &str| {
            let mut reply = Vec::with_capacity(3 + message.len());
            reply.extend_from_slice(&[UART_STATUS_ERROR, 0, 0]);
            reply.extend_from_slice(message.as_bytes());
            reply
        };
        if payload.len() < 2 {
            return error("UART frame must contain slot and 0x88 request");
        }
        let slot = payload[0];
        let request = &payload[1..];
        if request.first() != Some(&UART_COMMAND) {
            return error("UART request must start with 0x88");
        }
        let Some(leased) = lease_slot else {
            return error("lease a slot before opening its target UART");
        };
        if slot != leased || self.held_slot(client_id).ok().flatten() != Some(slot) {
            return error("UART slot does not match the client lease");
        }
        if !self.uart_supported {
            return error(
                "transmitter firmware does not provide target UART over KittyLink; update the firmware",
            );
        }
        if let Some(retry_ms) = self.uart_wait_ms(slot) {
            let mut reply = vec![UART_STATUS_WAIT, 0, 0];
            reply[1..3].copy_from_slice(&retry_ms.to_le_bytes());
            return reply;
        }
        let (job, receiver) = uart_job(slot, request.to_vec());
        let result = if self.core_tx.send(job).is_ok() {
            receiver
                .recv_timeout(Duration::from_secs(12))
                .map_err(|_| "UART forwarding timed out".to_string())
                .and_then(|result| result)
        } else {
            Err("gateway worker is not running".to_string())
        };
        match result {
            Ok(response) => {
                let mut reply = Vec::with_capacity(3 + response.len());
                reply.extend_from_slice(&[UART_STATUS_OK, 0, 0]);
                reply.extend_from_slice(&response);
                reply
            }
            Err(message) => error(&message),
        }
    }

    fn next_client_id(&self) -> u64 {
        self.next_client_id.fetch_add(1, Ordering::Relaxed)
    }

    fn query_slots(&self) -> Result<Vec<SlotInfo>, String> {
        let (job, receiver) = slots_job();
        self.core_tx
            .send(job)
            .map_err(|_| "gateway worker is not running".to_string())?;
        let mut slots = receiver
            .recv_timeout(Duration::from_secs(10))
            .map_err(|_| "slot query timed out".to_string())??;
        let leases = self
            .leases
            .lock()
            .map_err(|_| "lease table is poisoned".to_string())?;
        for slot in &mut slots {
            slot.busy =
                leases.owners.contains_key(&slot.slot) || leases.closing.contains(&slot.slot);
            slot.waiting_clients = leases
                .waiters
                .get(&slot.slot)
                .map_or(0, |queue| queue.len() as u32);
        }
        Ok(slots)
    }

    fn lease(&self, client_id: u64, slot: u8, wait: bool) -> Result<LeaseOutcome, String> {
        {
            let mut table = self
                .leases
                .lock()
                .map_err(|_| "lease table is poisoned".to_string())?;
            if let Some(outcome) = table.existing_lease(client_id, slot) {
                return outcome;
            }
        }
        let slots = self.query_slots()?;
        if !slots.iter().any(|entry| entry.slot == slot) {
            return Err(format!("slot {slot} is not configured on the transmitter"));
        }
        let mut table = self
            .leases
            .lock()
            .map_err(|_| "lease table is poisoned".to_string())?;
        if let Some(outcome) = table.existing_lease(client_id, slot) {
            return outcome;
        }

        if let Some(owner) = table.owners.get(&slot) {
            if !wait {
                return Err(format!("slot {slot} is busy (client {owner})"));
            }
        } else if !table.closing.contains(&slot)
            && !table
                .waiters
                .get(&slot)
                .is_some_and(|queue| !queue.is_empty())
        {
            table.owners.insert(slot, client_id);
            return Ok(LeaseOutcome::Granted);
        } else if !wait {
            return Err(format!("slot {slot} has queued clients"));
        }

        let queue = table.waiters.entry(slot).or_default();
        queue.push_back(client_id);
        Ok(LeaseOutcome::Waiting {
            position: queue.len() as u32,
        })
    }

    fn held_slot(&self, client_id: u64) -> Result<Option<u8>, String> {
        let table = self
            .leases
            .lock()
            .map_err(|_| "lease table is poisoned".to_string())?;
        Ok(table
            .owners
            .iter()
            .find_map(|(&slot, &owner)| (owner == client_id).then_some(slot)))
    }

    fn release(&self, client_id: u64, slot: u8) -> Result<ReleaseOutcome, String> {
        let mut table = self
            .leases
            .lock()
            .map_err(|_| "lease table is poisoned".to_string())?;
        match table.owners.get(&slot).copied() {
            Some(owner) if owner == client_id => {
                table.owners.remove(&slot);
                table.closing.insert(slot);
                Ok(ReleaseOutcome::Released)
            }
            owner => {
                let mut cancelled = false;
                if let Some(queue) = table.waiters.get_mut(&slot) {
                    if let Some(index) = queue.iter().position(|&waiter| waiter == client_id) {
                        queue.remove(index);
                        cancelled = true;
                    }
                }
                if cancelled {
                    if table
                        .waiters
                        .get(&slot)
                        .is_some_and(|queue| queue.is_empty())
                    {
                        table.waiters.remove(&slot);
                    }
                    Ok(ReleaseOutcome::Cancelled)
                } else if owner.is_some() {
                    Err(format!("slot {slot} is held by another client"))
                } else {
                    Err(format!("slot {slot} is not leased"))
                }
            }
        }
    }

    fn disconnect_client(&self, client_id: u64) -> Result<Option<u8>, String> {
        let mut table = self
            .leases
            .lock()
            .map_err(|_| "lease table is poisoned".to_string())?;
        let waiting_slots: Vec<u8> = table
            .waiters
            .iter()
            .filter_map(|(&slot, queue)| queue.contains(&client_id).then_some(slot))
            .collect();
        for slot in waiting_slots {
            let mut remove_queue = false;
            if let Some(queue) = table.waiters.get_mut(&slot) {
                queue.retain(|&owner| owner != client_id);
                remove_queue = queue.is_empty();
            }
            if remove_queue {
                table.waiters.remove(&slot);
            }
        }
        let owned_slot = table
            .owners
            .iter()
            .find_map(|(&slot, &owner)| (owner == client_id).then_some(slot));
        if let Some(slot) = owned_slot {
            table.owners.remove(&slot);
            table.closing.insert(slot);
        }
        Ok(owned_slot)
    }

    fn finish_close(&self, slot: u8) -> Result<(), String> {
        let mut table = self
            .leases
            .lock()
            .map_err(|_| "lease table is poisoned".to_string())?;
        table.closing.remove(&slot);
        Ok(())
    }

    fn manage(&self, request: ManageRequest) -> Result<(), String> {
        let action = request.action.trim();
        let slot = request
            .slot
            .ok_or_else(|| "manage request has no slot".to_string())?;
        if slot >= 8 {
            return Err(format!("slot {slot} is outside 0..7"));
        }
        if matches!(action, "pair" | "clear") {
            let leases = self
                .leases
                .lock()
                .map_err(|_| "lease table is poisoned".to_string())?;
            if leases.owners.contains_key(&slot) || leases.closing.contains(&slot) {
                return Err(format!("slot {slot} is busy; release it first"));
            }
        }
        let alias = request.alias.trim().to_string();
        if action == "alias" {
            if alias.as_bytes().contains(&0) {
                return Err("alias cannot contain NUL bytes".into());
            }
            if alias.as_bytes().len() > 16 {
                return Err("alias is longer than 16 bytes".into());
            }
        }
        let command = match action {
            "pair" => RadioManage::Pair(slot),
            "alias" => RadioManage::SetAlias { slot, alias },
            "clear" => RadioManage::Clear(slot),
            _ => return Err(format!("unsupported manage action '{action}'")),
        };
        let (job, receiver) = manage_job(command);
        self.core_tx
            .send(job)
            .map_err(|_| "gateway worker is not running".to_string())?;
        receiver
            .recv_timeout(Duration::from_secs(12))
            .map_err(|_| "manage operation timed out".to_string())?
    }
}

pub fn serve(
    listener: TcpListener,
    shared: Arc<SharedState>,
    shutdown: Arc<AtomicBool>,
) -> io::Result<()> {
    listener.set_nonblocking(true)?;
    while !shutdown.load(Ordering::Acquire) {
        match listener.accept() {
            Ok((stream, _peer)) => {
                // On Windows an accepted socket can inherit the listener's non-blocking flag.
                // Client handlers use blocking framed reads, so clear it explicitly.
                stream.set_nonblocking(false)?;
                if shared.active_clients.load(Ordering::Acquire) >= 32 {
                    drop(stream);
                    continue;
                }
                let state = Arc::clone(&shared);
                thread::spawn(move || {
                    state.active_clients.fetch_add(1, Ordering::AcqRel);
                    if let Err(error) = handle_client(stream, Arc::clone(&state)) {
                        eprintln!("KittyLink client error: {error}");
                    }
                    state.active_clients.fetch_sub(1, Ordering::AcqRel);
                });
            }
            Err(error) if error.kind() == io::ErrorKind::WouldBlock => {
                thread::sleep(Duration::from_millis(10));
            }
            Err(error) if error.kind() == io::ErrorKind::Interrupted => {}
            Err(error) => return Err(error),
        }
    }
    Ok(())
}

fn handle_client(mut stream: TcpStream, shared: Arc<SharedState>) -> io::Result<()> {
    stream.set_nodelay(true)?;
    let writer_stream = stream.try_clone()?;
    let (response_tx, response_rx) = mpsc::channel::<QueuedResponse>();
    let writer_shared = Arc::clone(&shared);
    let writer =
        thread::spawn(move || response_writer_loop(writer_stream, response_rx, writer_shared));

    let mut authenticated = false;
    let mut client_id = 0u64;
    let mut lease_slot = None;
    let mut pending_done = VecDeque::new();
    let loop_result: io::Result<()> = (|| {
        let mut failure = None;
        loop {
            if pending_done.len() >= MAX_DAP_IN_FLIGHT_PER_CLIENT {
                if let Err(error) = wait_for_response(&mut pending_done) {
                    failure = Some(error);
                    break;
                }
            }

            let frame = match read_frame(&mut stream) {
                Ok(Some(frame)) => frame,
                Ok(None) => break,
                Err(error) => {
                    failure = Some(error);
                    break;
                }
            };

            if !authenticated {
                if frame.kind != FrameType::Hello {
                    queue_json(
                        &response_tx,
                        &mut pending_done,
                        FrameType::HelloResponse,
                        &HelloResponse {
                            ok: false,
                            error: Some("HELLO is required before other requests".into()),
                            token: None,
                            client_id: None,
                            slots: Vec::new(),
                        },
                    )?;
                    continue;
                }
                match authenticate(&frame, &shared) {
                    Ok(response) => {
                        authenticated = true;
                        client_id = response
                            .client_id
                            .unwrap_or_else(|| shared.next_client_id());
                        queue_json(
                            &response_tx,
                            &mut pending_done,
                            FrameType::HelloResponse,
                            &response,
                        )?;
                    }
                    Err(message) => queue_json(
                        &response_tx,
                        &mut pending_done,
                        FrameType::HelloResponse,
                        &HelloResponse {
                            ok: false,
                            error: Some(message),
                            token: None,
                            client_id: None,
                            slots: Vec::new(),
                        },
                    )?,
                }
                continue;
            }

            let queued = match frame.kind {
                FrameType::Hello => Some(queued_json(
                    FrameType::HelloResponse,
                    &HelloResponse {
                        ok: false,
                        error: Some("connection is already authenticated".into()),
                        token: None,
                        client_id: None,
                        slots: Vec::new(),
                    },
                )?),
                FrameType::Ping => Some(queued_json(
                    FrameType::PingResponse,
                    &PingResponse {
                        ok: true,
                        version: PROTOCOL_VERSION,
                        uart: shared.uart_supported,
                    },
                )?),
                FrameType::Slots => {
                    let response = match shared.query_slots() {
                        Ok(slots) => SlotsResponse {
                            ok: true,
                            error: None,
                            slots,
                        },
                        Err(error) => SlotsResponse {
                            ok: false,
                            error: Some(error),
                            slots: Vec::new(),
                        },
                    };
                    Some(queued_json(FrameType::SlotsResponse, &response)?)
                }
                FrameType::Manage => {
                    drain_responses(&mut pending_done)?;
                    let request: ManageRequest = serde_json::from_slice(&frame.payload)
                        .map_err(|error| io::Error::new(io::ErrorKind::InvalidData, error))?;
                    let response = match shared.manage(request) {
                        Ok(()) => ManageResponse {
                            ok: true,
                            error: None,
                        },
                        Err(error) => ManageResponse {
                            ok: false,
                            error: Some(error),
                        },
                    };
                    Some(queued_json(FrameType::ManageResponse, &response)?)
                }
                FrameType::Lease => {
                    drain_responses(&mut pending_done)?;
                    let request: LeaseRequest = serde_json::from_slice(&frame.payload)
                        .map_err(|error| io::Error::new(io::ErrorKind::InvalidData, error))?;
                    let response = match shared.lease(client_id, request.slot, request.wait) {
                        Ok(LeaseOutcome::Granted) => {
                            lease_slot = Some(request.slot);
                            LeaseResponse {
                                ok: true,
                                slot: request.slot,
                                error: None,
                                waiting: false,
                                queue_position: None,
                            }
                        }
                        Ok(LeaseOutcome::Waiting { position }) => LeaseResponse {
                            ok: true,
                            slot: request.slot,
                            error: None,
                            waiting: true,
                            queue_position: Some(position),
                        },
                        Err(error) => LeaseResponse {
                            ok: false,
                            slot: request.slot,
                            error: Some(error),
                            waiting: false,
                            queue_position: None,
                        },
                    };
                    Some(queued_json(FrameType::LeaseResponse, &response)?)
                }
                FrameType::Release => {
                    drain_responses(&mut pending_done)?;
                    let request: ReleaseRequest = serde_json::from_slice(&frame.payload)
                        .map_err(|error| io::Error::new(io::ErrorKind::InvalidData, error))?;
                    let released = shared.release(client_id, request.slot);
                    if matches!(released, Ok(ReleaseOutcome::Released)) {
                        if lease_slot == Some(request.slot) {
                            lease_slot = None;
                        }
                        close_slot(&shared, request.slot);
                        let _ = shared.finish_close(request.slot);
                    }
                    let response = match released {
                        Ok(_) => ReleaseResponse {
                            ok: true,
                            slot: request.slot,
                            error: None,
                        },
                        Err(error) => ReleaseResponse {
                            ok: false,
                            slot: request.slot,
                            error: Some(error),
                        },
                    };
                    Some(queued_json(FrameType::ReleaseResponse, &response)?)
                }
                FrameType::Dap => Some(prepare_dap_response(
                    &shared,
                    client_id,
                    lease_slot,
                    &frame.payload,
                )?),
                FrameType::Uart => {
                    let payload = shared.handle_uart(client_id, lease_slot, &frame.payload);
                    Some(ResponseWork::Frame(FrameType::UartResponse, payload))
                }
                FrameType::HelloResponse
                | FrameType::LeaseResponse
                | FrameType::ReleaseResponse
                | FrameType::SlotsResponse
                | FrameType::DapResponse
                | FrameType::PingResponse
                | FrameType::ManageResponse
                | FrameType::UartResponse => {
                    failure = Some(io::Error::new(
                        io::ErrorKind::InvalidData,
                        "client sent a response frame",
                    ));
                    break;
                }
            };
            if let Some(work) = queued {
                if let Err(error) = queue_work(&response_tx, &mut pending_done, work) {
                    failure = Some(error);
                    break;
                }
            }
        }
        match failure {
            Some(error) => Err(error),
            None => Ok(()),
        }
    })();

    drop(response_tx);
    let writer_result = writer
        .join()
        .map_err(|_| io::Error::other("KittyLink response writer panicked"))?;

    if authenticated {
        if let Ok(Some(slot)) = shared.disconnect_client(client_id) {
            close_slot(&shared, slot);
            let _ = shared.finish_close(slot);
        }
    }
    match loop_result {
        Err(error) => Err(error),
        Ok(()) => writer_result,
    }
}

fn response_writer_loop(
    mut stream: TcpStream,
    receiver: Receiver<QueuedResponse>,
    shared: Arc<SharedState>,
) -> io::Result<()> {
    let mut failure = None;
    for queued in receiver {
        let result = match queued.work {
            ResponseWork::Frame(kind, payload) => write_frame(&mut stream, kind, &payload),
            ResponseWork::DapJob { slot, receiver } => {
                let result = receiver
                    .recv_timeout(Duration::from_secs(12))
                    .map_err(|_| "DAP forwarding timed out".to_string())
                    .and_then(|result| result);
                shared.dap_finished(slot);
                write_dap_result(&mut stream, result)
            }
        };
        let completion = match &result {
            Ok(()) => Ok(()),
            Err(error) => Err(io::Error::new(error.kind(), error.to_string())),
        };
        let _ = queued.done.send(completion);
        if let Err(error) = result {
            if failure.is_none() {
                failure = Some(error);
            }
        }
    }
    match failure {
        Some(error) => Err(error),
        None => Ok(()),
    }
}

fn queue_work(
    sender: &Sender<QueuedResponse>,
    pending_done: &mut VecDeque<Receiver<io::Result<()>>>,
    work: ResponseWork,
) -> io::Result<()> {
    let (done_tx, done_rx) = mpsc::channel();
    sender
        .send(QueuedResponse {
            work,
            done: done_tx,
        })
        .map_err(|_| io::Error::new(io::ErrorKind::BrokenPipe, "response writer stopped"))?;
    pending_done.push_back(done_rx);
    Ok(())
}

fn wait_for_response(pending_done: &mut VecDeque<Receiver<io::Result<()>>>) -> io::Result<()> {
    let receiver = pending_done.pop_front().ok_or_else(|| {
        io::Error::new(io::ErrorKind::BrokenPipe, "response writer queue is empty")
    })?;
    receiver
        .recv()
        .map_err(|_| io::Error::new(io::ErrorKind::BrokenPipe, "response writer stopped"))?
}

fn drain_responses(pending_done: &mut VecDeque<Receiver<io::Result<()>>>) -> io::Result<()> {
    while !pending_done.is_empty() {
        wait_for_response(pending_done)?;
    }
    Ok(())
}

fn queued_json<T: serde::Serialize>(kind: FrameType, value: &T) -> io::Result<ResponseWork> {
    Ok(ResponseWork::Frame(kind, json_frame(value)?))
}

fn queue_json<T: serde::Serialize>(
    sender: &Sender<QueuedResponse>,
    pending_done: &mut VecDeque<Receiver<io::Result<()>>>,
    kind: FrameType,
    value: &T,
) -> io::Result<()> {
    queue_work(sender, pending_done, queued_json(kind, value)?)
}

fn authenticate(frame: &Frame, shared: &SharedState) -> Result<HelloResponse, String> {
    let request: HelloRequest = serde_json::from_slice(&frame.payload)
        .map_err(|_| "HELLO payload is not valid JSON".to_string())?;
    if request.version != PROTOCOL_VERSION {
        return Err(format!(
            "unsupported KittyLink protocol version {} (gateway uses {PROTOCOL_VERSION})",
            request.version
        ));
    }
    if request.client.len() > 128
        || request.token.len() > 256
        || request.pairing_code.len() > 32
        || request.client.chars().any(char::is_control)
    {
        return Err("HELLO field is too long or contains a control character".into());
    }
    let outcome = shared
        .auth
        .lock()
        .map_err(|_| "authentication table is poisoned".to_string())?
        .authenticate(&request.token, &request.pairing_code)?;
    if let Some(code) = outcome.rotated_pairing_code {
        println!("KittyLink pairing accepted; next one-time pairing code: {code}");
    }
    let client_id = shared.next_client_id();
    let slots = shared.query_slots()?;
    Ok(HelloResponse {
        ok: true,
        error: None,
        token: Some(outcome.token),
        client_id: Some(client_id),
        slots,
    })
}

fn prepare_dap_response(
    shared: &SharedState,
    client_id: u64,
    lease_slot: Option<u8>,
    payload: &[u8],
) -> io::Result<ResponseWork> {
    if payload.len() < 2 {
        return Ok(ResponseWork::Frame(
            FrameType::DapResponse,
            dap_error_payload("DAP frame must contain slot and command"),
        ));
    }
    let slot = payload[0];
    let dap = &payload[1..];
    let Some(leased) = lease_slot else {
        return Ok(ResponseWork::Frame(
            FrameType::DapResponse,
            dap_error_payload("lease a slot before sending DAP packets"),
        ));
    };
    if slot != leased || shared.held_slot(client_id).ok().flatten() != Some(slot) {
        return Ok(ResponseWork::Frame(
            FrameType::DapResponse,
            dap_error_payload("DAP slot does not match the client lease"),
        ));
    }
    let (job, receiver) = forward_job(slot, dap.to_vec());
    if shared.core_tx.send(job).is_err() {
        return Ok(ResponseWork::Frame(
            FrameType::DapResponse,
            dap_error_payload("gateway worker is not running"),
        ));
    }
    shared.dap_started(slot);
    Ok(ResponseWork::DapJob { slot, receiver })
}

fn write_dap_result(stream: &mut TcpStream, result: JobResult<Vec<u8>>) -> io::Result<()> {
    match result {
        Ok(response) => {
            let mut output = Vec::with_capacity(1 + response.len());
            output.push(0);
            output.extend_from_slice(&response);
            write_frame(stream, FrameType::DapResponse, &output)
        }
        Err(error) => write_dap_error(stream, &error),
    }
}

fn dap_error_payload(message: &str) -> Vec<u8> {
    let mut payload = Vec::with_capacity(1 + message.len());
    payload.push(1);
    payload.extend_from_slice(message.as_bytes());
    payload
}

fn write_dap_error(stream: &mut TcpStream, message: &str) -> io::Result<()> {
    write_frame(stream, FrameType::DapResponse, &dap_error_payload(message))
}

fn close_slot(shared: &SharedState, slot: u8) {
    let (job, receiver) = close_job(slot);
    if shared.core_tx.send(job).is_ok() {
        let _ = receiver.recv_timeout(Duration::from_secs(3));
    }
}

pub fn local_endpoint(listener: &TcpListener) -> io::Result<SocketAddr> {
    listener.local_addr()
}
