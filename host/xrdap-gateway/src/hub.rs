use std::fmt;
use std::time::Duration;

use xrdap::raw::control::{
    parse_radio_peer_slot, parse_radio_peer_summary, parse_radio_simple_ack,
    radio_clear_slot_request, radio_pair_request, radio_peer_slot_request,
    radio_peers_summary_request, radio_scan_peers_request, radio_set_alias_request,
    OP_RADIO_CLEAR_SLOT, OP_RADIO_PAIR, OP_RADIO_PEERS, OP_RADIO_SCAN_PEERS, OP_RADIO_SET_ALIAS,
};
use xrdap::raw::transport::Transport;

use crate::protocol::SlotInfo;

pub const HUB_COMMAND: u8 = 0x87;
pub const HUB_FEATURE: u32 = 1 << 8;
pub const UART_COMMAND: u8 = 0x88;
pub const UART_FEATURE: u32 = 1 << 9;
const HUB_FORWARD: u8 = 1;
const HUB_CLOSE: u8 = 2;
const HUB_OVERHEAD: usize = 5;
const HUB_MAX_DAP_PACKET: usize = 1024 - HUB_OVERHEAD;

#[derive(Debug)]
pub enum HubError {
    Transport(String),
    Protocol(String),
    Radio(String),
    Unsupported(String),
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum RadioManage {
    Pair(u8),
    SetAlias { slot: u8, alias: String },
    Clear(u8),
}

impl fmt::Display for HubError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::Transport(message)
            | Self::Protocol(message)
            | Self::Radio(message)
            | Self::Unsupported(message) => f.write_str(message),
        }
    }
}

impl std::error::Error for HubError {}

pub struct HubClient<T: Transport> {
    transport: T,
    timeout: Duration,
    features: u32,
}

impl<T: Transport> HubClient<T> {
    pub fn new(transport: T, timeout: Duration) -> Self {
        Self {
            transport,
            timeout,
            features: 0,
        }
    }

    pub fn features(&self) -> u32 {
        self.features
    }

    pub fn supports_uart(&self) -> bool {
        self.features & UART_FEATURE != 0
    }

    pub fn list_slots(&mut self) -> Result<Vec<SlotInfo>, HubError> {
        let summary_request = radio_peers_summary_request();
        let raw = self
            .transport
            .control(&summary_request)
            .map_err(|error| HubError::Transport(error.to_string()))?
            .ok_or_else(|| HubError::Unsupported("probe has no control port".into()))?;
        let summary = parse_radio_peer_summary(OP_RADIO_PEERS, &raw)
            .map_err(|error| HubError::Protocol(error.to_string()))?;
        let mut scan_available = true;
        let mut scan_verified_mask = 0u8;
        let mut online_mask = 0u8;
        let mut rssi = [-128i8; 8];
        let mut slots = Vec::new();
        for slot in 0..summary.slot_count {
            let bit = 1u8 << slot;
            if summary.valid_mask & bit == 0 {
                continue;
            }
            if scan_available {
                let scan_request = radio_scan_peers_request(Some(bit));
                let scan_raw = self
                    .transport
                    .control(&scan_request)
                    .map_err(|error| HubError::Transport(error.to_string()))?;
                if let Some(scan_raw) = scan_raw {
                    if let Ok(scan) = parse_radio_peer_summary(OP_RADIO_SCAN_PEERS, &scan_raw) {
                        scan_verified_mask |= bit;
                        if scan.online_mask & bit != 0 {
                            online_mask |= bit;
                            if let Some(value) =
                                scan.rssi[usize::from(slot)].filter(|value| *value > -128)
                            {
                                rssi[usize::from(slot)] = value;
                            }
                        }
                        std::thread::sleep(Duration::from_millis(5));
                    } else {
                        scan_available = false;
                    }
                } else {
                    scan_available = false;
                }
            }
            let request =
                radio_peer_slot_request(slot).map_err(|e| HubError::Protocol(e.to_string()))?;
            let raw = self
                .transport
                .control(&request)
                .map_err(|error| HubError::Transport(error.to_string()))?
                .ok_or_else(|| HubError::Unsupported("probe has no control port".into()))?;
            let detail =
                parse_radio_peer_slot(&raw).map_err(|e| HubError::Protocol(e.to_string()))?;
            let scan_verified = scan_verified_mask & bit != 0;
            let online = scan_verified && online_mask & bit != 0;
            slots.push(SlotInfo {
                slot,
                valid: detail.valid,
                online,
                scan_verified,
                alias: detail.alias,
                rssi: if online {
                    Some(rssi[usize::from(slot)]).filter(|value| *value > -128)
                } else {
                    None
                },
                busy: false,
                waiting_clients: 0,
            });
        }
        Ok(slots)
    }

    pub fn ensure_hub_support(&mut self) -> Result<(), HubError> {
        self.transport
            .send(&[0x80])
            .map_err(|error| HubError::Transport(error.to_string()))?;
        let response = self
            .transport
            .recv(self.timeout)
            .map_err(|error| HubError::Transport(error.to_string()))?;
        if response.len() < 7 || response[0] != 0x80 || response[1] != 0 {
            return Err(HubError::Protocol("vendor capability query failed".into()));
        }
        let features = u32::from_le_bytes(response[3..7].try_into().expect("feature bytes"));
        self.features = features;
        if features & HUB_FEATURE == 0 {
            return Err(HubError::Unsupported(
                "transmitter firmware does not provide the KittyLink 0x87 Hub command".into(),
            ));
        }
        Ok(())
    }

    pub fn forward(&mut self, slot: u8, dap: &[u8]) -> Result<Vec<u8>, HubError> {
        if slot >= 8 {
            return Err(HubError::Protocol(format!("slot {slot} is outside 0..7")));
        }
        if dap.is_empty() || dap.len() > HUB_MAX_DAP_PACKET {
            return Err(HubError::Protocol(format!(
                "DAP packet size {} is outside 1..={HUB_MAX_DAP_PACKET}",
                dap.len()
            )));
        }
        let mut request = Vec::with_capacity(HUB_OVERHEAD + dap.len());
        request.extend_from_slice(&[HUB_COMMAND, HUB_FORWARD, slot]);
        request.extend_from_slice(&(dap.len() as u16).to_le_bytes());
        request.extend_from_slice(dap);
        self.transport
            .send(&request)
            .map_err(|error| HubError::Transport(error.to_string()))?;
        let response = self
            .transport
            .recv(self.timeout)
            .map_err(|error| HubError::Transport(error.to_string()))?;
        let mut reply = parse_hub_response(&response, slot)?;
        clamp_dap_info_packet_size(dap, &mut reply);
        Ok(reply)
    }

    /// 通过 Hub 的独立槽位会话访问接收端目标 UART。
    pub fn uart(&mut self, slot: u8, request: &[u8]) -> Result<Vec<u8>, HubError> {
        if request.first() != Some(&UART_COMMAND) {
            return Err(HubError::Protocol(
                "target UART request must start with 0x88".into(),
            ));
        }
        self.forward(slot, request)
    }

    pub fn close(&mut self, slot: u8) -> Result<(), HubError> {
        self.transport
            .send(&[HUB_COMMAND, HUB_CLOSE, slot])
            .map_err(|error| HubError::Transport(error.to_string()))?;
        let response = self
            .transport
            .recv(self.timeout)
            .map_err(|error| HubError::Transport(error.to_string()))?;
        parse_hub_response(&response, slot).map(|_| ())
    }

    pub fn manage(&mut self, command: RadioManage) -> Result<(), HubError> {
        let (request, op) = match command {
            RadioManage::Pair(slot) => {
                if slot >= 8 {
                    return Err(HubError::Protocol(format!("slot {slot} is outside 0..7")));
                }
                (
                    radio_pair_request(Some(slot))
                        .map_err(|error| HubError::Protocol(error.to_string()))?,
                    OP_RADIO_PAIR,
                )
            }
            RadioManage::SetAlias { slot, alias } => {
                if slot >= 8 {
                    return Err(HubError::Protocol(format!("slot {slot} is outside 0..7")));
                }
                (
                    radio_set_alias_request(slot, &alias)
                        .map_err(|error| HubError::Protocol(error.to_string()))?,
                    OP_RADIO_SET_ALIAS,
                )
            }
            RadioManage::Clear(slot) => {
                if slot >= 8 {
                    return Err(HubError::Protocol(format!("slot {slot} is outside 0..7")));
                }
                (radio_clear_slot_request(Some(slot)), OP_RADIO_CLEAR_SLOT)
            }
        };
        let response = self
            .transport
            .control(&request)
            .map_err(|error| HubError::Transport(error.to_string()))?
            .ok_or_else(|| HubError::Unsupported("probe has no control port".into()))?;
        parse_radio_simple_ack(op, &response).map_err(|error| HubError::Protocol(error.to_string()))
    }

    pub fn into_inner(self) -> T {
        self.transport
    }
}

pub fn parse_hub_response(response: &[u8], expected_slot: u8) -> Result<Vec<u8>, HubError> {
    if response.len() < HUB_OVERHEAD || response[0] != HUB_COMMAND {
        return Err(HubError::Protocol("malformed 0x87 Hub response".into()));
    }
    if response[2] != expected_slot {
        return Err(HubError::Protocol(format!(
            "Hub answered for slot {}, expected {expected_slot}",
            response[2]
        )));
    }
    let status = response[1];
    let len = u16::from_le_bytes([response[3], response[4]]) as usize;
    if response.len() != HUB_OVERHEAD + len {
        return Err(HubError::Protocol(
            "Hub reply length does not match frame".into(),
        ));
    }
    if status != 0 {
        let text = match status {
            1 => "bad Hub request",
            2 => "slot is not configured",
            3 => "radio or remote target did not answer",
            _ => "unknown Hub error",
        };
        return Err(HubError::Radio(text.into()));
    }
    if len == 0 {
        return Err(HubError::Protocol("Hub returned an empty DAP reply".into()));
    }
    Ok(response[HUB_OVERHEAD..].to_vec())
}

/// 将发送端返回的 DAP_Info(0xFF) 包长钳制到 0x87 Hub 可承载的 DAP 数据上限。
/// 这样即使发送端固件尚未升级，网关也能阻止 OpenOCD 发送 1020+ 字节的 DAP 包。
fn clamp_dap_info_packet_size(request: &[u8], response: &mut [u8]) {
    if request.len() < 2
        || request[0] != 0x00
        || request[1] != 0xFF
        || response.len() < 4
        || response[0] != 0x00
        || response[1] != 0x02
    {
        return;
    }
    let advertised = u16::from_le_bytes([response[2], response[3]]);
    if advertised <= HUB_MAX_DAP_PACKET as u16 {
        return;
    }
    let clamped = (HUB_MAX_DAP_PACKET as u16).to_le_bytes();
    response[2] = clamped[0];
    response[3] = clamped[1];
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn response_validation_checks_slot_and_length() {
        let ok = [0x87, 0, 2, 2, 0, 0x02, 0x00];
        assert_eq!(parse_hub_response(&ok, 2).unwrap(), [0x02, 0x00]);
        assert!(parse_hub_response(&ok, 1).is_err());
        assert!(parse_hub_response(&ok[..6], 2).is_err());
        let radio_error = [0x87, 3, 2, 0, 0];
        assert!(matches!(
            parse_hub_response(&radio_error, 2),
            Err(HubError::Radio(_))
        ));
    }

    #[test]
    fn dap_info_packet_size_is_clamped_to_hub_payload() {
        let mut response = [0x00, 0x02, 0x00, 0x04];
        clamp_dap_info_packet_size(&[0x00, 0xFF], &mut response);
        assert_eq!(response, [0x00, 0x02, 0xFB, 0x03]);

        let mut small = [0x00, 0x02, 0x00, 0x02];
        clamp_dap_info_packet_size(&[0x00, 0xFF], &mut small);
        assert_eq!(small, [0x00, 0x02, 0x00, 0x02]);
    }
}
