use std::net::TcpListener;
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::time::Duration;

use clap::Parser;
use kittylink_gateway::auth::AuthStore;
use kittylink_gateway::core::spawn_core;
use kittylink_gateway::hub::HubClient;
use kittylink_gateway::server::{serve, SharedState};
use xrdap::raw::transport::usb::UsbTransport;

#[derive(Debug, Parser)]
#[command(
    name = "kittylink-gateway",
    about = "KittyLink multi-client wireless debug gateway"
)]
struct Args {
    /// TCP address to listen on.
    #[arg(long, default_value = "0.0.0.0:8765")]
    listen: String,

    /// USB serial number of the transmitter probe. The only attached probe is used when omitted.
    #[arg(long)]
    serial: Option<String>,

    /// File storing hashed persistent access tokens.
    #[arg(long)]
    state: Option<PathBuf>,

    /// Initial six-digit one-time pairing code.
    #[arg(long)]
    pair_code: Option<String>,

    /// Reusable six-digit pairing code. Overrides the rotating one-time code.
    #[arg(long)]
    fixed_pair_code: Option<String>,

    /// Disable pairing/token authentication. Intended only for isolated lab networks.
    #[arg(long)]
    no_auth: bool,

    /// Remove all stored gateway access tokens and exit.
    #[arg(long)]
    revoke_all: bool,

    /// DAP frames served before one background UART request gets a turn.
    #[arg(long, default_value_t = 4)]
    interactive_burst: usize,

    /// Timeout for one USB/radio exchange.
    #[arg(long, default_value_t = 3)]
    timeout_seconds: u64,
}

fn main() {
    if let Err(error) = run(Args::parse()) {
        eprintln!("kittylink-gateway: {error}");
        std::process::exit(1);
    }
}

fn run(args: Args) -> Result<(), Box<dyn std::error::Error>> {
    if let Some(code) = &args.fixed_pair_code {
        if code.len() != 6 || !code.bytes().all(|byte| byte.is_ascii_digit()) {
            return Err("--fixed-pair-code must contain exactly six digits".into());
        }
    }
    let state_path = args.state.or_else(AuthStore::default_state_path);
    let mut auth = AuthStore::load(
        state_path,
        args.pair_code.as_deref(),
        args.no_auth,
        args.fixed_pair_code.as_deref(),
    )?;
    if args.revoke_all {
        auth.revoke_all()?;
        println!("KittyLink persistent tokens revoked");
        return Ok(());
    }

    let timeout = Duration::from_secs(args.timeout_seconds.max(1));
    let transport = UsbTransport::open(args.serial.as_deref())?;
    let mut hub = HubClient::new(transport, timeout);
    hub.ensure_hub_support()?;
    let uart_supported = hub.supports_uart();
    let pipeline_depth = if hub.supports_hub_pipeline() { 4 } else { 1 };
    let initial_slots = hub.list_slots()?;
    let transport = hub.into_inner();

    let (core_tx, _core_thread) =
        spawn_core(transport, args.interactive_burst, pipeline_depth, timeout);
    let shared = Arc::new(SharedState::new(auth, core_tx, uart_supported));
    let listener = TcpListener::bind(&args.listen)?;
    let endpoint = listener.local_addr()?;
    let shutdown = Arc::new(AtomicBool::new(false));
    {
        let shutdown = Arc::clone(&shutdown);
        ctrlc::set_handler(move || shutdown.store(true, Ordering::Release))?;
    }

    println!("KittyLink gateway listening on {endpoint}");
    println!(
        "Target UART over KittyLink: {}",
        if uart_supported {
            "enabled"
        } else {
            "unavailable (update transmitter/receiver firmware)"
        }
    );
    println!("Hub pipeline depth: {}", pipeline_depth);
    if args.no_auth {
        println!("Authentication: disabled");
    } else if args.fixed_pair_code.is_some() {
        println!(
            "Pairing code (fixed): {}",
            shared
                .auth
                .lock()
                .map_err(|_| "authentication table is poisoned")?
                .pairing_code()
        );
    } else {
        println!(
            "Pairing code (one use): {}",
            shared
                .auth
                .lock()
                .map_err(|_| "authentication table is poisoned")?
                .pairing_code()
        );
    }
    if initial_slots.is_empty() {
        println!("Configured receiver slots: none yet");
    } else {
        println!("Configured receiver slots:");
        for slot in &initial_slots {
            println!(
                "  {}: {} [{}]",
                slot.slot,
                if slot.alias.is_empty() {
                    "(no alias)"
                } else {
                    &slot.alias
                },
                if slot.online { "online" } else { "offline" }
            );
        }
    }

    serve(listener, shared, shutdown)?;
    Ok(())
}
