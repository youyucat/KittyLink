use std::collections::HashMap;
use std::io;
use std::net::{SocketAddr, TcpListener, TcpStream};
use std::sync::atomic::{AtomicBool, AtomicU64, AtomicUsize, Ordering};
use std::sync::mpsc::Sender;
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::{Duration, Instant};

use crate::auth::AuthStore;
use crate::core::{close_job, forward_job, manage_job, slots_job, uart_job, Job};
use crate::hub::{RadioManage, UART_COMMAND};
use crate::protocol::{
    json_frame, read_frame, write_frame, Frame, FrameType, HelloRequest, HelloResponse,
    LeaseRequest, LeaseResponse, ManageRequest, ManageResponse, PingResponse, ReleaseRequest,
    ReleaseResponse, SlotInfo, SlotsResponse, UART_STATUS_ERROR, UART_STATUS_OK, UART_STATUS_WAIT,
    PROTOCOL_VERSION,
};

#[derive(Default)]
struct SlotActivity {
    dap_in_flight: usize,
    last_dap: Option<Instant>,
}

pub struct SharedState {
    pub auth: Mutex<AuthStore>,
    leases: Mutex<HashMap<u8, u64>>,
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
            leases: Mutex::new(HashMap::new()),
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
            let mut reply =
                Vec::with_capacity(3 + message.len());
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
            slot.busy = leases.contains_key(&slot.slot);
        }
        Ok(slots)
    }

    fn lease(&self, client_id: u64, slot: u8) -> Result<(), String> {
        let slots = self.query_slots()?;
        if !slots.iter().any(|entry| entry.slot == slot) {
            return Err(format!("slot {slot} is not configured on the transmitter"));
        }
        let mut leases = self
            .leases
            .lock()
            .map_err(|_| "lease table is poisoned".to_string())?;
        if let Some((&held_slot, _)) = leases.iter().find(|(_, owner)| **owner == client_id) {
            if held_slot != slot {
                return Err(format!(
                    "client already holds slot {held_slot}; release it first"
                ));
            }
            return Ok(());
        }
        if let Some(owner) = leases.get(&slot) {
            return Err(format!("slot {slot} is busy (client {owner})"));
        }
        leases.insert(slot, client_id);
        Ok(())
    }

    fn held_slot(&self, client_id: u64) -> Result<Option<u8>, String> {
        let leases = self
            .leases
            .lock()
            .map_err(|_| "lease table is poisoned".to_string())?;
        Ok(leases
            .iter()
            .find_map(|(&slot, &owner)| (owner == client_id).then_some(slot)))
    }

    fn release(&self, client_id: u64, slot: u8) -> Result<(), String> {
        let mut leases = self
            .leases
            .lock()
            .map_err(|_| "lease table is poisoned".to_string())?;
        match leases.get(&slot).copied() {
            Some(owner) if owner == client_id => {
                leases.remove(&slot);
                Ok(())
            }
            Some(_) => Err(format!("slot {slot} is held by another client")),
            None => Err(format!("slot {slot} is not leased")),
        }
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
            if leases.contains_key(&slot) {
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
                    if let Err(error) = handle_client(stream, &state) {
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

fn handle_client(mut stream: TcpStream, shared: &SharedState) -> io::Result<()> {
    stream.set_nodelay(true)?;
    let mut authenticated = false;
    let mut client_id = 0u64;
    let mut lease_slot = None;

    loop {
        let Some(frame) = read_frame(&mut stream)? else {
            break;
        };
        if !authenticated {
            if frame.kind != FrameType::Hello {
                send_hello_error(&mut stream, "HELLO is required before other requests")?;
                continue;
            }
            match authenticate(&frame, shared) {
                Ok(response) => {
                    authenticated = true;
                    client_id = response
                        .client_id
                        .unwrap_or_else(|| shared.next_client_id());
                    write_json(&mut stream, FrameType::HelloResponse, &response)?;
                }
                Err(message) => send_hello_error(&mut stream, &message)?,
            }
            continue;
        }

        match frame.kind {
            FrameType::Hello => {
                let response = HelloResponse {
                    ok: false,
                    error: Some("connection is already authenticated".into()),
                    token: None,
                    client_id: None,
                    slots: Vec::new(),
                };
                write_json(&mut stream, FrameType::HelloResponse, &response)?;
            }
            FrameType::Ping => {
                write_json(
                    &mut stream,
                    FrameType::PingResponse,
                    &PingResponse {
                        ok: true,
                        version: PROTOCOL_VERSION,
                        uart: shared.uart_supported,
                    },
                )?;
            }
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
                write_json(&mut stream, FrameType::SlotsResponse, &response)?;
            }
            FrameType::Manage => {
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
                write_json(&mut stream, FrameType::ManageResponse, &response)?;
            }
            FrameType::Lease => {
                let request: LeaseRequest = serde_json::from_slice(&frame.payload)
                    .map_err(|error| io::Error::new(io::ErrorKind::InvalidData, error))?;
                let response = match shared.lease(client_id, request.slot) {
                    Ok(()) => {
                        lease_slot = Some(request.slot);
                        LeaseResponse {
                            ok: true,
                            slot: request.slot,
                            error: None,
                        }
                    }
                    Err(error) => LeaseResponse {
                        ok: false,
                        slot: request.slot,
                        error: Some(error),
                    },
                };
                write_json(&mut stream, FrameType::LeaseResponse, &response)?;
            }
            FrameType::Release => {
                let request: ReleaseRequest = serde_json::from_slice(&frame.payload)
                    .map_err(|error| io::Error::new(io::ErrorKind::InvalidData, error))?;
                let released = shared.release(client_id, request.slot);
                if released.is_ok() && lease_slot == Some(request.slot) {
                    lease_slot = None;
                    close_slot(shared, request.slot);
                }
                let response = match released {
                    Ok(()) => ReleaseResponse {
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
                write_json(&mut stream, FrameType::ReleaseResponse, &response)?;
            }
            FrameType::Dap => {
                write_dap_response(&mut stream, shared, client_id, lease_slot, &frame.payload)?;
            }
            FrameType::Uart => {
                let payload = shared.handle_uart(client_id, lease_slot, &frame.payload);
                write_frame(&mut stream, FrameType::UartResponse, &payload)?;
            }
            FrameType::HelloResponse
            | FrameType::LeaseResponse
            | FrameType::ReleaseResponse
            | FrameType::SlotsResponse
            | FrameType::DapResponse
            | FrameType::PingResponse
            | FrameType::ManageResponse
            | FrameType::UartResponse => {
                return Err(io::Error::new(
                    io::ErrorKind::InvalidData,
                    "client sent a response frame",
                ));
            }
        }
    }

    if authenticated {
        if let Some(slot) = lease_slot {
            let _ = shared.release(client_id, slot);
            close_slot(shared, slot);
        }
    }
    Ok(())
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

fn write_dap_response(
    stream: &mut TcpStream,
    shared: &SharedState,
    client_id: u64,
    lease_slot: Option<u8>,
    payload: &[u8],
) -> io::Result<()> {
    if payload.len() < 2 {
        return write_dap_error(stream, "DAP frame must contain slot and command");
    }
    let slot = payload[0];
    let dap = &payload[1..];
    let Some(leased) = lease_slot else {
        return write_dap_error(stream, "lease a slot before sending DAP packets");
    };
    if slot != leased || shared.held_slot(client_id).ok().flatten() != Some(slot) {
        return write_dap_error(stream, "DAP slot does not match the client lease");
    }
    let (job, receiver) = forward_job(slot, dap.to_vec());
    shared.dap_started(slot);
    let result = if shared.core_tx.send(job).is_ok() {
        receiver
            .recv_timeout(Duration::from_secs(12))
            .map_err(|_| "DAP forwarding timed out".to_string())
            .and_then(|result| result)
    } else {
        Err("gateway worker is not running".to_string())
    };
    shared.dap_finished(slot);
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

fn write_dap_error(stream: &mut TcpStream, message: &str) -> io::Result<()> {
    let mut payload = Vec::with_capacity(1 + message.len());
    payload.push(1);
    payload.extend_from_slice(message.as_bytes());
    write_frame(stream, FrameType::DapResponse, &payload)
}

fn send_hello_error(stream: &mut TcpStream, message: &str) -> io::Result<()> {
    let response = HelloResponse {
        ok: false,
        error: Some(message.to_string()),
        token: None,
        client_id: None,
        slots: Vec::new(),
    };
    write_json(stream, FrameType::HelloResponse, &response)
}

fn write_json<T: serde::Serialize>(
    stream: &mut TcpStream,
    kind: FrameType,
    value: &T,
) -> io::Result<()> {
    let bytes = json_frame(value)?;
    write_frame(stream, kind, &bytes)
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
