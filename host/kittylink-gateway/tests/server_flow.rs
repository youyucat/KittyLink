use std::collections::VecDeque;
use std::net::{TcpListener, TcpStream};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Condvar, Mutex};
use std::thread;
use std::time::Duration;

use kittylink_gateway::auth::AuthStore;
use kittylink_gateway::core::spawn_core;
use kittylink_gateway::protocol::{
    read_frame, write_frame, FrameType, HelloRequest, HelloResponse, LeaseRequest, LeaseResponse,
    ManageRequest, ManageResponse, PingResponse, SlotInfo, SlotsResponse, UART_STATUS_OK,
    UART_STATUS_WAIT,
};
use kittylink_gateway::server::{serve, SharedState};
use xrdap::raw::control::{
    OP_RADIO_CLEAR_SLOT, OP_RADIO_PAIR, OP_RADIO_PEERS, OP_RADIO_SCAN_PEERS, OP_RADIO_SET_ALIAS,
    STATUS_OK,
};
use xrdap::raw::transport::Transport;

#[derive(Default)]
struct FakeState {
    closed_slots: Vec<u8>,
    forwarded: Vec<(u8, Vec<u8>)>,
    manage_requests: Vec<Vec<u8>>,
    scan_queries: usize,
}

struct FakeTransport {
    pending: VecDeque<Vec<u8>>,
    state: Arc<Mutex<FakeState>>,
    batch_gate: Option<Arc<BatchGate>>,
}

struct BatchGate {
    count: Mutex<usize>,
    ready: Condvar,
    expected: usize,
}

impl FakeTransport {
    fn new(state: Arc<Mutex<FakeState>>) -> Self {
        Self {
            pending: VecDeque::new(),
            state,
            batch_gate: None,
        }
    }

    fn with_batch_gate(state: Arc<Mutex<FakeState>>, expected: usize) -> Self {
        Self {
            pending: VecDeque::new(),
            state,
            batch_gate: Some(Arc::new(BatchGate {
                count: Mutex::new(0),
                ready: Condvar::new(),
                expected,
            })),
        }
    }
}

impl Transport for FakeTransport {
    fn send(&mut self, request: &[u8]) -> xrdap::Result<()> {
        match request {
            [0x80] => {
                let mut response = vec![0x80, 0x00, 0x02];
                let features = 0x0F_u32 | (1 << 6) | (1 << 7) | (1 << 8) | (1 << 9);
                response.extend_from_slice(&features.to_le_bytes());
                response.extend_from_slice(&[0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0]);
                self.pending.push_back(response);
            }
            [0x87, 1, slot, len_lo, len_hi, dap @ ..] => {
                let len = u16::from_le_bytes([*len_lo, *len_hi]) as usize;
                if len != dap.len() {
                    return Err(xrdap::Error::protocol("bad fake Hub request"));
                }
                self.state
                    .lock()
                    .unwrap()
                    .forwarded
                    .push((*slot, dap.to_vec()));
                let mut response = vec![0x87, 0, *slot];
                response.extend_from_slice(&(dap.len() as u16).to_le_bytes());
                response.extend_from_slice(dap);
                self.pending.push_back(response);
                if let Some(gate) = &self.batch_gate {
                    let mut count = gate.count.lock().unwrap();
                    *count += 1;
                    if *count >= gate.expected {
                        gate.ready.notify_all();
                    }
                }
            }
            [0x87, 2, slot] => {
                self.state.lock().unwrap().closed_slots.push(*slot);
                self.pending.push_back(vec![0x87, 0, *slot, 0, 0]);
            }
            _ => {
                return Err(xrdap::Error::protocol(
                    "unexpected request in fake transport",
                ))
            }
        }
        Ok(())
    }

    fn recv(&mut self, _timeout: Duration) -> xrdap::Result<Vec<u8>> {
        if let Some(gate) = &self.batch_gate {
            let count = gate.count.lock().unwrap();
            let (count, _) = gate
                .ready
                .wait_timeout_while(count, Duration::from_millis(500), |count| {
                    *count < gate.expected
                })
                .unwrap();
            if *count < gate.expected {
                return Err(xrdap::Error::Timeout(
                    "USB batch did not submit four requests before recv".into(),
                ));
            }
        }
        self.pending
            .pop_front()
            .ok_or_else(|| xrdap::Error::Timeout("no fake response queued".into()))
    }

    fn describe(&self) -> String {
        "Fake KittyLink transmitter".into()
    }

    fn control(&mut self, request: &[u8]) -> xrdap::Result<Option<Vec<u8>>> {
        let response = match request {
            [OP_RADIO_PEERS] => {
                let mut out = vec![OP_RADIO_PEERS, STATUS_OK, 8, 0, 0b0000_0011, 0b0000_0001];
                out.extend_from_slice(&[-128i8; 8].map(|value| value as u8));
                out
            }
            [OP_RADIO_SCAN_PEERS, _mask] => {
                self.state.lock().unwrap().scan_queries += 1;
                let mut out = vec![
                    OP_RADIO_SCAN_PEERS,
                    STATUS_OK,
                    8,
                    0,
                    0b0000_0011,
                    0b0000_0000,
                ];
                out.extend_from_slice(&[-128i8; 8].map(|value| value as u8));
                out
            }
            [OP_RADIO_PEERS, 0] => slot_detail(0, false, "motor-a"),
            [OP_RADIO_PEERS, 1] => slot_detail(1, false, "sensor-b"),
            [OP_RADIO_PAIR, 2] => {
                self.state
                    .lock()
                    .unwrap()
                    .manage_requests
                    .push(request.to_vec());
                vec![OP_RADIO_PAIR, STATUS_OK]
            }
            [OP_RADIO_SET_ALIAS, 2, ..] => {
                self.state
                    .lock()
                    .unwrap()
                    .manage_requests
                    .push(request.to_vec());
                vec![OP_RADIO_SET_ALIAS, STATUS_OK]
            }
            [OP_RADIO_CLEAR_SLOT, 2] => {
                self.state
                    .lock()
                    .unwrap()
                    .manage_requests
                    .push(request.to_vec());
                vec![OP_RADIO_CLEAR_SLOT, STATUS_OK]
            }
            _ => return Err(xrdap::Error::protocol("unexpected control request")),
        };
        Ok(Some(response))
    }
}

fn slot_detail(slot: u8, online: bool, alias: &str) -> Vec<u8> {
    let mut out = vec![
        OP_RADIO_PEERS,
        STATUS_OK,
        slot,
        1,
        0,
        u8::from(online),
        (-42i8) as u8,
    ];
    out.extend_from_slice(&(0x1000u32 + slot as u32).to_le_bytes());
    out.extend_from_slice(&[slot; 12]);
    let mut alias_bytes = [0u8; 16];
    alias_bytes[..alias.len()].copy_from_slice(alias.as_bytes());
    out.extend_from_slice(&alias_bytes);
    out
}

fn write_json<T: serde::Serialize>(stream: &mut TcpStream, kind: FrameType, value: &T) {
    let bytes = serde_json::to_vec(value).unwrap();
    write_frame(stream, kind, &bytes).unwrap();
}

fn hello(stream: &mut TcpStream, code: &str, token: &str) -> HelloResponse {
    write_json(
        stream,
        FrameType::Hello,
        &HelloRequest {
            version: 1,
            client: "integration-test".into(),
            pairing_code: code.into(),
            token: token.into(),
        },
    );
    let frame = read_frame(stream).unwrap().unwrap();
    assert_eq!(frame.kind, FrameType::HelloResponse);
    serde_json::from_slice(&frame.payload).unwrap()
}

fn lease(stream: &mut TcpStream, slot: u8) -> LeaseResponse {
    write_json(
        stream,
        FrameType::Lease,
        &LeaseRequest { slot, wait: false },
    );
    let frame = read_frame(stream).unwrap().unwrap();
    assert_eq!(frame.kind, FrameType::LeaseResponse);
    serde_json::from_slice(&frame.payload).unwrap()
}

fn lease_wait(stream: &mut TcpStream, slot: u8, wait: bool) -> serde_json::Value {
    write_json(
        stream,
        FrameType::Lease,
        &serde_json::json!({ "slot": slot, "wait": wait }),
    );
    let frame = read_frame(stream).unwrap().unwrap();
    assert_eq!(frame.kind, FrameType::LeaseResponse);
    serde_json::from_slice(&frame.payload).unwrap()
}

fn release(stream: &mut TcpStream, slot: u8) -> serde_json::Value {
    write_json(
        stream,
        FrameType::Release,
        &serde_json::json!({ "slot": slot }),
    );
    let frame = read_frame(stream).unwrap().unwrap();
    assert_eq!(frame.kind, FrameType::ReleaseResponse);
    serde_json::from_slice(&frame.payload).unwrap()
}

fn manage(stream: &mut TcpStream, action: &str, slot: Option<u8>, alias: &str) -> ManageResponse {
    write_json(
        stream,
        FrameType::Manage,
        &ManageRequest {
            action: action.into(),
            slot,
            alias: alias.into(),
        },
    );
    let frame = read_frame(stream).unwrap().unwrap();
    assert_eq!(frame.kind, FrameType::ManageResponse);
    serde_json::from_slice(&frame.payload).unwrap()
}

#[test]
fn pipelined_same_slot_dap_requests_are_batched_and_answered_in_order() {
    let fake = Arc::new(Mutex::new(FakeState::default()));
    let transport = FakeTransport::with_batch_gate(Arc::clone(&fake), 4);
    let (core_tx, _core_thread) = spawn_core(transport, 2, 4, Duration::from_secs(1));
    let auth = AuthStore::load(None, Some("123456"), false, None).unwrap();
    let shared = Arc::new(SharedState::new(auth, core_tx, true));
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let address = listener.local_addr().unwrap();
    let shutdown = Arc::new(AtomicBool::new(false));
    {
        let shared = Arc::clone(&shared);
        let shutdown = Arc::clone(&shutdown);
        thread::spawn(move || serve(listener, shared, shutdown).unwrap());
    }

    let mut client = TcpStream::connect(address).unwrap();
    let paired = hello(&mut client, "123456", "");
    assert!(paired.ok);
    assert!(lease(&mut client, 0).ok);
    for marker in 1_u8..=4 {
        write_frame(&mut client, FrameType::Dap, &[0, 0x05, marker]).unwrap();
    }
    for marker in 1_u8..=4 {
        let answer = read_frame(&mut client).unwrap().unwrap();
        assert_eq!(answer.kind, FrameType::DapResponse);
        assert_eq!(answer.payload, [0, 0x05, marker]);
    }
    drop(client);
    for _ in 0..50 {
        if fake.lock().unwrap().closed_slots.contains(&0) {
            break;
        }
        thread::sleep(Duration::from_millis(20));
    }
    shutdown.store(true, Ordering::Release);
    assert_eq!(fake.lock().unwrap().forwarded.len(), 4);
}

#[test]
fn authenticated_clients_hold_separate_slots_and_forward_interleaved_dap() {
    let fake = Arc::new(Mutex::new(FakeState::default()));
    let transport = FakeTransport::new(Arc::clone(&fake));
    let (core_tx, _core_thread) = spawn_core(transport, 2, 1, Duration::from_secs(1));
    let auth = AuthStore::load(None, Some("123456"), false, None).unwrap();
    let shared = Arc::new(SharedState::new(auth, core_tx, true));
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let address = listener.local_addr().unwrap();
    let shutdown = Arc::new(AtomicBool::new(false));
    {
        let shared = Arc::clone(&shared);
        let shutdown = Arc::clone(&shutdown);
        thread::spawn(move || serve(listener, shared, shutdown).unwrap());
    }

    let mut pc_b = TcpStream::connect(address).unwrap();
    let paired = hello(&mut pc_b, "123456", "");
    assert!(paired.ok);
    let token = paired.token.unwrap();
    assert_eq!(paired.slots.len(), 2);
    assert!(paired
        .slots
        .iter()
        .all(|slot| slot.scan_verified && !slot.online && slot.rssi.is_none()));

    let mut pc_c = TcpStream::connect(address).unwrap();
    let reused = hello(&mut pc_c, "", &token);
    assert!(reused.ok);

    let mut pc_d = TcpStream::connect(address).unwrap();
    assert!(hello(&mut pc_d, "", &token).ok);

    assert!(manage(&mut pc_b, "pair", Some(2), "").ok);
    assert!(manage(&mut pc_c, "alias", Some(2), "receiver-c").ok);
    assert!(manage(&mut pc_b, "clear", Some(2), "").ok);

    assert!(lease(&mut pc_b, 0).ok);
    assert!(!lease(&mut pc_b, 1).ok, "one client owns at most one slot");
    assert!(lease(&mut pc_c, 1).ok);
    let busy = lease(&mut pc_d, 0);
    assert!(!busy.ok);
    assert!(busy.error.unwrap().contains("busy"));

    write_frame(&mut pc_b, FrameType::Dap, &[0, 0x02, 0x01]).unwrap();
    write_frame(&mut pc_c, FrameType::Dap, &[1, 0x05, 0x20, 0x00]).unwrap();
    let b_answer = read_frame(&mut pc_b).unwrap().unwrap();
    let c_answer = read_frame(&mut pc_c).unwrap().unwrap();
    assert_eq!(b_answer.kind, FrameType::DapResponse);
    assert_eq!(&b_answer.payload, &[0, 0x02, 0x01]);
    assert_eq!(&c_answer.payload, &[0, 0x05, 0x20, 0x00]);

    write_vector(&mut pc_b, FrameType::Slots);
    let slots_frame = read_frame(&mut pc_b).unwrap().unwrap();
    assert_eq!(slots_frame.kind, FrameType::SlotsResponse);
    let slots: SlotsResponse = serde_json::from_slice(&slots_frame.payload).unwrap();
    assert!(slots.ok);
    let busy_slots = slots
        .slots
        .iter()
        .filter(|slot: &&SlotInfo| slot.busy)
        .count();
    assert_eq!(busy_slots, 2);

    write_vector(&mut pc_b, FrameType::Ping);
    let ping_frame = read_frame(&mut pc_b).unwrap().unwrap();
    assert_eq!(ping_frame.kind, FrameType::PingResponse);
    let ping: PingResponse = serde_json::from_slice(&ping_frame.payload).unwrap();
    assert!(ping.ok);

    drop(pc_b);
    drop(pc_c);
    drop(pc_d);
    for _ in 0..50 {
        if fake.lock().unwrap().closed_slots.len() >= 2 {
            break;
        }
        thread::sleep(Duration::from_millis(20));
    }
    shutdown.store(true, Ordering::Release);
    let state = fake.lock().unwrap();
    assert_eq!(state.forwarded.len(), 2);
    assert!(state.closed_slots.contains(&0));
    assert!(state.closed_slots.contains(&1));
    assert!(state.scan_queries > 0);
    assert_eq!(
        state.manage_requests,
        [
            vec![OP_RADIO_PAIR, 2],
            {
                let mut request = vec![OP_RADIO_SET_ALIAS, 2];
                request.extend_from_slice(b"receiver-c");
                request
            },
            vec![OP_RADIO_CLEAR_SLOT, 2],
        ]
    );
}

fn write_vector(stream: &mut TcpStream, kind: FrameType) {
    write_frame(stream, kind, &[]).unwrap();
}

fn uart(stream: &mut TcpStream, slot: u8, request: &[u8]) -> Vec<u8> {
    let mut payload = Vec::with_capacity(1 + request.len());
    payload.push(slot);
    payload.extend_from_slice(request);
    write_frame(stream, FrameType::Uart, &payload).unwrap();
    let frame = read_frame(stream).unwrap().unwrap();
    assert_eq!(frame.kind, FrameType::UartResponse);
    frame.payload
}

#[test]
fn same_slot_clients_queue_in_fifo_order_and_hand_off_after_release() {
    let fake = Arc::new(Mutex::new(FakeState::default()));
    let transport = FakeTransport::new(Arc::clone(&fake));
    let (core_tx, _core_thread) = spawn_core(transport, 2, 1, Duration::from_secs(1));
    let auth = AuthStore::load(None, Some("123456"), false, None).unwrap();
    let shared = Arc::new(SharedState::new(auth, core_tx, true));
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let address = listener.local_addr().unwrap();
    let shutdown = Arc::new(AtomicBool::new(false));
    {
        let shared = Arc::clone(&shared);
        let shutdown = Arc::clone(&shutdown);
        thread::spawn(move || serve(listener, shared, shutdown).unwrap());
    }

    let mut pc_a = TcpStream::connect(address).unwrap();
    let paired = hello(&mut pc_a, "123456", "");
    let token = paired.token.unwrap();
    let mut pc_b = TcpStream::connect(address).unwrap();
    assert!(hello(&mut pc_b, "", &token).ok);
    let mut pc_c = TcpStream::connect(address).unwrap();
    assert!(hello(&mut pc_c, "", &token).ok);

    assert!(lease(&mut pc_a, 0).ok);
    let b_queued = lease_wait(&mut pc_b, 0, true);
    assert_eq!(b_queued["ok"], true);
    assert_eq!(b_queued["waiting"], true);
    assert_eq!(b_queued["queue_position"], 1);
    let c_queued = lease_wait(&mut pc_c, 0, true);
    assert_eq!(c_queued["ok"], true);
    assert_eq!(c_queued["waiting"], true);
    assert_eq!(c_queued["queue_position"], 2);
    let scans_after_queue = fake.lock().unwrap().scan_queries;

    assert_eq!(release(&mut pc_a, 0)["ok"], true);

    // The second waiter polls first, but FIFO order keeps it behind the current head.
    let c_still_waiting = lease_wait(&mut pc_c, 0, true);
    assert_eq!(c_still_waiting["waiting"], true);
    assert_eq!(c_still_waiting["queue_position"], 2);

    let b_granted = lease_wait(&mut pc_b, 0, true);
    assert_eq!(b_granted["ok"], true);
    assert_eq!(b_granted["waiting"], false);
    assert_eq!(
        fake.lock().unwrap().scan_queries,
        scans_after_queue,
        "queued lease polling must not rescan the transmitter"
    );

    write_frame(&mut pc_b, FrameType::Dap, &[0, 0x02, 0x01]).unwrap();
    let b_answer = read_frame(&mut pc_b).unwrap().unwrap();
    assert_eq!(b_answer.kind, FrameType::DapResponse);
    assert_eq!(&b_answer.payload, &[0, 0x02, 0x01]);

    write_frame(&mut pc_c, FrameType::Dap, &[0, 0x02, 0x01]).unwrap();
    let c_denied = read_frame(&mut pc_c).unwrap().unwrap();
    assert_eq!(c_denied.kind, FrameType::DapResponse);
    assert_eq!(c_denied.payload[0], 1);

    assert_eq!(release(&mut pc_b, 0)["ok"], true);
    let c_granted = lease_wait(&mut pc_c, 0, true);
    assert_eq!(c_granted["ok"], true);
    assert_eq!(c_granted["waiting"], false);
    write_frame(&mut pc_c, FrameType::Dap, &[0, 0x02, 0x01]).unwrap();
    let c_answer = read_frame(&mut pc_c).unwrap().unwrap();
    assert_eq!(c_answer.kind, FrameType::DapResponse);
    assert_eq!(&c_answer.payload, &[0, 0x02, 0x01]);

    let mut pc_d = TcpStream::connect(address).unwrap();
    assert!(hello(&mut pc_d, "", &token).ok);
    assert_eq!(lease_wait(&mut pc_d, 0, true)["queue_position"], 1);
    let mut pc_e = TcpStream::connect(address).unwrap();
    assert!(hello(&mut pc_e, "", &token).ok);
    assert_eq!(lease_wait(&mut pc_e, 0, true)["queue_position"], 2);

    write_vector(&mut pc_a, FrameType::Slots);
    let slots_frame = read_frame(&mut pc_a).unwrap().unwrap();
    let slots: SlotsResponse = serde_json::from_slice(&slots_frame.payload).unwrap();
    let slot_zero = slots.slots.iter().find(|slot| slot.slot == 0).unwrap();
    assert!(slot_zero.busy);
    assert_eq!(slot_zero.waiting_clients, 2);

    // A queued client can cancel without disturbing the active owner.
    assert_eq!(release(&mut pc_d, 0)["ok"], true);
    assert_eq!(lease_wait(&mut pc_e, 0, true)["queue_position"], 1);

    // Dropping the active owner also releases the slot and lets the queue head take it.
    drop(pc_c);
    let mut e_granted = serde_json::Value::Null;
    for _ in 0..50 {
        e_granted = lease_wait(&mut pc_e, 0, true);
        if e_granted["waiting"] == false {
            break;
        }
        thread::sleep(Duration::from_millis(20));
    }
    assert_eq!(e_granted["ok"], true);
    assert_eq!(e_granted["waiting"], false);

    drop(pc_a);
    drop(pc_b);
    drop(pc_d);
    drop(pc_e);
    shutdown.store(true, Ordering::Release);
}

#[test]
fn uart_waits_for_same_slot_dap_but_runs_on_another_slot() {
    let fake = Arc::new(Mutex::new(FakeState::default()));
    let transport = FakeTransport::new(Arc::clone(&fake));
    let (core_tx, _core_thread) = spawn_core(transport, 2, 1, Duration::from_secs(1));
    let auth = AuthStore::load(None, Some("123456"), false, None).unwrap();
    let shared = Arc::new(SharedState::new(auth, core_tx, true));
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let address = listener.local_addr().unwrap();
    let shutdown = Arc::new(AtomicBool::new(false));
    {
        let shared = Arc::clone(&shared);
        let shutdown = Arc::clone(&shutdown);
        thread::spawn(move || serve(listener, shared, shutdown).unwrap());
    }

    let mut pc_b = TcpStream::connect(address).unwrap();
    let paired = hello(&mut pc_b, "123456", "");
    let token = paired.token.unwrap();
    let mut pc_c = TcpStream::connect(address).unwrap();
    assert!(hello(&mut pc_c, "", &token).ok);
    assert!(lease(&mut pc_b, 0).ok);
    assert!(lease(&mut pc_c, 1).ok);

    // No DAP activity yet: UART works and carries the 0x88 payload through Hub.
    let hello_request = [0x88, 0x00];
    let reply = uart(&mut pc_b, 0, &hello_request);
    assert_eq!(&reply[..4], &[UART_STATUS_OK, 0, 0, 0x88]);

    // DAP on slot 0 makes a following UART poll on the same slot wait.
    write_frame(&mut pc_b, FrameType::Dap, &[0, 0x02, 0x01]).unwrap();
    assert_eq!(
        read_frame(&mut pc_b).unwrap().unwrap().kind,
        FrameType::DapResponse
    );
    let waited = uart(&mut pc_b, 0, &hello_request);
    assert_eq!(waited[0], UART_STATUS_WAIT);
    assert!(u16::from_le_bytes([waited[1], waited[2]]) > 0);

    // Another slot is independent: slot 1's UART is not blocked by slot 0's DAP.
    let other = uart(&mut pc_c, 1, &hello_request);
    assert_eq!(&other[..4], &[UART_STATUS_OK, 0, 0, 0x88]);

    // Once the quiet window elapses, slot 0's UART resumes.
    thread::sleep(Duration::from_millis(150));
    let resumed = uart(&mut pc_b, 0, &hello_request);
    assert_eq!(&resumed[..4], &[UART_STATUS_OK, 0, 0, 0x88]);

    shutdown.store(true, Ordering::Release);
}
