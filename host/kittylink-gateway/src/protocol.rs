use std::io::{self, Read, Write};

use serde::{Deserialize, Serialize};

pub const MAGIC: [u8; 4] = *b"KLY1";
pub const MAX_FRAME_PAYLOAD: usize = 64 * 1024;
pub const PROTOCOL_VERSION: u8 = 1;
pub const UART_STATUS_OK: u8 = 0;
pub const UART_STATUS_WAIT: u8 = 1;
pub const UART_STATUS_ERROR: u8 = 2;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
pub enum FrameType {
    Hello = 0x01,
    Lease = 0x02,
    Release = 0x03,
    Slots = 0x04,
    Dap = 0x05,
    Ping = 0x06,
    Manage = 0x07,
    Uart = 0x08,
    HelloResponse = 0x81,
    LeaseResponse = 0x82,
    ReleaseResponse = 0x83,
    SlotsResponse = 0x84,
    DapResponse = 0x85,
    PingResponse = 0x86,
    ManageResponse = 0x87,
    UartResponse = 0x88,
}

impl FrameType {
    pub fn from_u8(value: u8) -> io::Result<Self> {
        match value {
            0x01 => Ok(Self::Hello),
            0x02 => Ok(Self::Lease),
            0x03 => Ok(Self::Release),
            0x04 => Ok(Self::Slots),
            0x05 => Ok(Self::Dap),
            0x06 => Ok(Self::Ping),
            0x07 => Ok(Self::Manage),
            0x08 => Ok(Self::Uart),
            0x81 => Ok(Self::HelloResponse),
            0x82 => Ok(Self::LeaseResponse),
            0x83 => Ok(Self::ReleaseResponse),
            0x84 => Ok(Self::SlotsResponse),
            0x85 => Ok(Self::DapResponse),
            0x86 => Ok(Self::PingResponse),
            0x87 => Ok(Self::ManageResponse),
            0x88 => Ok(Self::UartResponse),
            _ => Err(io::Error::new(
                io::ErrorKind::InvalidData,
                format!("unknown KittyLink frame type 0x{value:02X}"),
            )),
        }
    }
}

#[derive(Debug)]
pub struct Frame {
    pub kind: FrameType,
    pub payload: Vec<u8>,
}

pub fn write_frame<W: Write>(writer: &mut W, kind: FrameType, payload: &[u8]) -> io::Result<()> {
    if payload.len() > MAX_FRAME_PAYLOAD {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            format!("KittyLink frame payload exceeds {MAX_FRAME_PAYLOAD} bytes"),
        ));
    }
    let mut frame = Vec::with_capacity(9 + payload.len());
    frame.extend_from_slice(&MAGIC);
    frame.push(kind as u8);
    frame.extend_from_slice(&(payload.len() as u32).to_le_bytes());
    frame.extend_from_slice(payload);
    writer.write_all(&frame)?;
    writer.flush()
}

pub fn read_frame<R: Read>(reader: &mut R) -> io::Result<Option<Frame>> {
    let mut first = [0u8; 1];
    loop {
        match reader.read(&mut first) {
            Ok(0) => return Ok(None),
            Ok(_) => break,
            Err(error) if error.kind() == io::ErrorKind::Interrupted => continue,
            Err(error) => return Err(error),
        }
    }
    let mut rest = [0u8; 8];
    reader.read_exact(&mut rest)?;
    let mut magic = [0u8; 4];
    magic[0] = first[0];
    magic[1..4].copy_from_slice(&rest[0..3]);
    if magic != MAGIC {
        return Err(io::Error::new(
            io::ErrorKind::InvalidData,
            "invalid KittyLink frame signature",
        ));
    }
    let kind = FrameType::from_u8(rest[3])?;
    let len = u32::from_le_bytes(rest[4..8].try_into().expect("four-byte length")) as usize;
    if len > MAX_FRAME_PAYLOAD {
        return Err(io::Error::new(
            io::ErrorKind::InvalidData,
            format!("KittyLink frame payload exceeds {MAX_FRAME_PAYLOAD} bytes"),
        ));
    }
    let mut payload = vec![0u8; len];
    reader.read_exact(&mut payload)?;
    Ok(Some(Frame { kind, payload }))
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
pub struct SlotInfo {
    pub slot: u8,
    pub valid: bool,
    pub online: bool,
    #[serde(default)]
    pub scan_verified: bool,
    pub alias: String,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub rssi: Option<i8>,
    pub busy: bool,
    #[serde(default)]
    pub waiting_clients: u32,
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
pub struct HelloRequest {
    pub version: u8,
    #[serde(default)]
    pub client: String,
    #[serde(default)]
    pub pairing_code: String,
    #[serde(default)]
    pub token: String,
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
pub struct HelloResponse {
    pub ok: bool,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub error: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub token: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub client_id: Option<u64>,
    #[serde(default)]
    pub slots: Vec<SlotInfo>,
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
pub struct LeaseRequest {
    pub slot: u8,
    #[serde(default)]
    pub wait: bool,
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
pub struct LeaseResponse {
    pub ok: bool,
    pub slot: u8,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub error: Option<String>,
    #[serde(default)]
    pub waiting: bool,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub queue_position: Option<u32>,
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
pub struct ReleaseRequest {
    pub slot: u8,
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
pub struct ReleaseResponse {
    pub ok: bool,
    pub slot: u8,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub error: Option<String>,
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
pub struct SlotsResponse {
    pub ok: bool,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub error: Option<String>,
    pub slots: Vec<SlotInfo>,
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
pub struct ManageRequest {
    pub action: String,
    #[serde(default)]
    pub slot: Option<u8>,
    #[serde(default)]
    pub alias: String,
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
pub struct ManageResponse {
    pub ok: bool,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub error: Option<String>,
}

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
pub struct PingResponse {
    pub ok: bool,
    pub version: u8,
    #[serde(default)]
    pub uart: bool,
}

pub fn json_frame<T: Serialize>(value: &T) -> io::Result<Vec<u8>> {
    serde_json::to_vec(value).map_err(|error| io::Error::new(io::ErrorKind::InvalidData, error))
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::Cursor;

    #[test]
    fn frame_round_trip_and_truncation() {
        let mut bytes = Vec::new();
        write_frame(&mut bytes, FrameType::Dap, &[1, 2, 3, 4]).unwrap();
        let mut cursor = Cursor::new(bytes.clone());
        let frame = read_frame(&mut cursor).unwrap().unwrap();
        assert_eq!(frame.kind, FrameType::Dap);
        assert_eq!(frame.payload, [1, 2, 3, 4]);
        assert!(read_frame(&mut cursor).unwrap().is_none());

        bytes.pop();
        assert!(read_frame(&mut Cursor::new(bytes)).is_err());
    }

    #[test]
    fn json_round_trip() {
        let request = HelloRequest {
            version: 1,
            client: "电脑 B".into(),
            pairing_code: "123456".into(),
            token: String::new(),
        };
        let bytes = json_frame(&request).unwrap();
        assert_eq!(
            serde_json::from_slice::<HelloRequest>(&bytes).unwrap(),
            request
        );
    }
}
