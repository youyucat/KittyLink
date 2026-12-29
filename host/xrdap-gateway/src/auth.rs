use std::collections::BTreeSet;
use std::fs;
use std::path::{Path, PathBuf};

use serde::{Deserialize, Serialize};
use sha2::{Digest, Sha256};

#[derive(Debug, Default, Serialize, Deserialize)]
struct StoredTokens {
    #[serde(default)]
    token_hashes: Vec<String>,
}

pub struct AuthStore {
    path: Option<PathBuf>,
    hashes: BTreeSet<String>,
    pairing_code: String,
    fixed_pairing_code: Option<String>,
    pub allow_anonymous: bool,
}

pub struct PairingOutcome {
    pub token: String,
    pub paired: bool,
    pub rotated_pairing_code: Option<String>,
}

impl AuthStore {
    pub fn load(
        path: Option<PathBuf>,
        pairing_code: Option<&str>,
        allow_anonymous: bool,
        fixed_pairing_code: Option<&str>,
    ) -> std::io::Result<Self> {
        let mut hashes = BTreeSet::new();
        if let Some(path) = &path {
            if path.exists() {
                let bytes = fs::read(path)?;
                let stored: StoredTokens = serde_json::from_slice(&bytes)
                    .map_err(|error| std::io::Error::new(std::io::ErrorKind::InvalidData, error))?;
                hashes.extend(stored.token_hashes);
            }
        }
        let initial_pairing_code = pairing_code
            .filter(|value| value.len() == 6 && value.bytes().all(|b| b.is_ascii_digit()))
            .map(str::to_string)
            .unwrap_or_else(random_pairing_code);
        let fixed_pairing_code = fixed_pairing_code
            .filter(|value| value.len() == 6 && value.bytes().all(|b| b.is_ascii_digit()))
            .map(str::to_string);
        let pairing_code = fixed_pairing_code.clone().unwrap_or(initial_pairing_code);
        Ok(Self {
            path,
            hashes,
            pairing_code,
            fixed_pairing_code,
            allow_anonymous,
        })
    }

    pub fn pairing_code(&self) -> &str {
        &self.pairing_code
    }

    pub fn authenticate(
        &mut self,
        token: &str,
        pairing_code: &str,
    ) -> Result<PairingOutcome, &'static str> {
        if !token.is_empty() && self.hashes.contains(&sha256_hex(token.as_bytes())) {
            return Ok(PairingOutcome {
                token: token.to_string(),
                paired: false,
                rotated_pairing_code: None,
            });
        }
        if pairing_code == self.pairing_code {
            let token = random_token();
            let hash = sha256_hex(token.as_bytes());
            self.hashes.insert(hash.clone());
            self.persist().map_err(|_| "cannot save gateway token")?;
            let rotated_pairing_code = if self.fixed_pairing_code.is_some() {
                None
            } else {
                self.pairing_code = random_pairing_code();
                Some(self.pairing_code.clone())
            };
            return Ok(PairingOutcome {
                token,
                paired: true,
                rotated_pairing_code,
            });
        }
        if self.allow_anonymous {
            return Ok(PairingOutcome {
                token: String::new(),
                paired: false,
                rotated_pairing_code: None,
            });
        }
        Err("invalid pairing code or token")
    }

    pub fn revoke_all(&mut self) -> std::io::Result<()> {
        self.hashes.clear();
        self.persist()
    }

    fn persist(&self) -> std::io::Result<()> {
        let Some(path) = &self.path else {
            return Ok(());
        };
        if let Some(parent) = path.parent() {
            fs::create_dir_all(parent)?;
        }
        let stored = StoredTokens {
            token_hashes: self.hashes.iter().cloned().collect(),
        };
        let bytes = serde_json::to_vec_pretty(&stored)
            .map_err(|error| std::io::Error::new(std::io::ErrorKind::InvalidData, error))?;
        let temp = path.with_extension("tmp");
        fs::write(&temp, &bytes)?;
        if path.exists() {
            fs::remove_file(path)?;
        }
        fs::rename(temp, path)
    }

    pub fn default_state_path() -> Option<PathBuf> {
        let base = std::env::var_os("APPDATA")
            .map(PathBuf::from)
            .or_else(|| std::env::var_os("HOME").map(|home| Path::new(&home).join(".config")))?;
        Some(base.join("KittyLink").join("gateway-state.json"))
    }
}

fn random_bytes<const N: usize>() -> [u8; N] {
    let mut out = [0u8; N];
    getrandom::getrandom(&mut out).expect("operating system random source");
    out
}

pub fn random_pairing_code() -> String {
    let raw = u32::from_le_bytes(random_bytes::<4>());
    format!("{:06}", 100_000 + raw % 900_000)
}

fn random_token() -> String {
    bytes_to_hex(&random_bytes::<32>())
}

fn sha256_hex(bytes: &[u8]) -> String {
    let digest = Sha256::digest(bytes);
    bytes_to_hex(&digest)
}

fn bytes_to_hex(bytes: &[u8]) -> String {
    const HEX: &[u8; 16] = b"0123456789abcdef";
    let mut out = String::with_capacity(bytes.len() * 2);
    for &byte in bytes {
        out.push(HEX[(byte >> 4) as usize] as char);
        out.push(HEX[(byte & 0x0F) as usize] as char);
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn pairing_code_is_single_use_and_token_is_reusable() {
        let mut auth = AuthStore::load(None, Some("123456"), false, None).unwrap();
        let first = auth.authenticate("", "123456").unwrap();
        assert!(first.paired);
        assert_eq!(first.token.len(), 64);
        assert_ne!(auth.pairing_code(), "123456");
        assert!(auth.authenticate("", "123456").is_err());
        let second = auth.authenticate(&first.token, "").unwrap();
        assert!(!second.paired);
        assert_eq!(second.token, first.token);
    }

    #[test]
    fn fixed_pairing_code_is_reusable() {
        let mut auth = AuthStore::load(None, None, false, Some("654321")).unwrap();
        let first = auth.authenticate("", "654321").unwrap();
        assert!(first.paired);
        assert!(first.rotated_pairing_code.is_none());
        assert_eq!(auth.pairing_code(), "654321");
        let second = auth.authenticate("", "654321").unwrap();
        assert!(second.paired);
        assert_ne!(second.token, first.token);
        assert_eq!(auth.pairing_code(), "654321");
    }
}
