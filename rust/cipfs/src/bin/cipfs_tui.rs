//! `cipfs-tui` — thin terminal shell over `cipfs::tui` (docs/PLAN_TUI.md).
//!
//! All state, rendering, and key handling live in the library (testable
//! with TestBackend); this binary only bootstraps the terminal, spawns the
//! pubsub pump, and runs the event loop.
//!
//! Usage: cipfs-tui <repo-path> [--online]
//!        cipfs-tui --demo
//!        cipfs-tui --screenshot <dir>
//!        cipfs-tui --version

use std::io;
use std::path::PathBuf;
use std::sync::mpsc::{channel, Receiver};
use std::time::{Duration, Instant};

use crossterm::{
    event::{self, Event},
    execute,
    terminal::{disable_raw_mode, enable_raw_mode, EnterAlternateScreen, LeaveAlternateScreen},
};
use ratatui::{backend::CrosstermBackend, Terminal};

use cipfs::tui::{demo, is_ctrl_c, screenshot, App, CipfsClient, Client, Message};

const REFRESH: Duration = Duration::from_secs(2);
const USAGE: &str = "usage: cipfs-tui <repo-path> [--online]\n       \
                     cipfs-tui --demo\n       \
                     cipfs-tui --screenshot <dir>\n       \
                     cipfs-tui --version";

/// Restores cooked mode + the main screen on quit, early `?` error, or panic.
struct TerminalGuard;

impl TerminalGuard {
    fn enter() -> io::Result<Self> {
        enable_raw_mode()?;
        execute!(io::stdout(), EnterAlternateScreen)?;
        Ok(Self)
    }
}

impl Drop for TerminalGuard {
    fn drop(&mut self) {
        let _ = disable_raw_mode();
        let _ = execute!(io::stdout(), LeaveAlternateScreen);
    }
}

fn flag_value<'a>(args: &'a [String], flag: &str) -> Option<&'a str> {
    let pos = args.iter().position(|a| a == flag)?;
    args.get(pos + 1).map(String::as_str)
}

fn main() -> io::Result<()> {
    let args: Vec<String> = std::env::args().skip(1).collect();
    if args.iter().any(|a| a == "--version") {
        println!("cipfs-tui {}", cipfs::version());
        return Ok(());
    }
    if let Some(dir) = flag_value(&args, "--screenshot") {
        let mut app = demo::demo_app();
        screenshot::write_all(PathBuf::from(dir).as_path(), &mut app)?;
        return Ok(());
    }
    if args.iter().any(|a| a == "--demo") {
        return run_demo();
    }
    let online = args.iter().any(|a| a == "--online");
    let Some(repo) = args.iter().find(|a| !a.starts_with("--")) else {
        eprintln!("{USAGE}");
        std::process::exit(2);
    };
    let repo = PathBuf::from(repo);
    if !repo.is_dir() {
        if let Err(e) = cipfs::init_repo(&repo) {
            eprintln!("{e}");
            std::process::exit(1);
        }
    }
    let node = match cipfs::Node::start(&repo, online) {
        Ok(n) => n,
        Err(e) => {
            eprintln!("{e}");
            std::process::exit(1);
        }
    };

    let msg_rx = spawn_pubsub_pump(&node);

    let client = CipfsClient::new(&node, &repo, online);
    let mut app = App::new(client.node_info());

    let _guard = TerminalGuard::enter()?;
    let mut terminal = Terminal::new(CrosstermBackend::new(io::stdout()))?;

    let mut last_refresh = Instant::now() - REFRESH;
    let result = loop {
        if last_refresh.elapsed() >= REFRESH {
            app.on_tick(&client);
            last_refresh = Instant::now();
        }
        while let Ok(m) = msg_rx.try_recv() {
            app.push_message(&m);
        }

        terminal.draw(|f| cipfs::tui::draw(f, &mut app))?;

        if event::poll(Duration::from_millis(200))? {
            if let Event::Key(key) = event::read()? {
                if is_ctrl_c(&key) || app.on_key(key.code) {
                    break Ok(());
                }
            }
        }
    };

    drop(terminal);
    drop(_guard);
    let _ = node.stop();
    result
}

fn run_demo() -> io::Result<()> {
    let mut app = demo::demo_app();

    let _guard = TerminalGuard::enter()?;
    let mut terminal = Terminal::new(CrosstermBackend::new(io::stdout()))?;

    let result = loop {
        terminal.draw(|f| cipfs::tui::draw(f, &mut app))?;

        if event::poll(Duration::from_millis(200))? {
            if let Event::Key(key) = event::read()? {
                if is_ctrl_c(&key) || app.on_key(key.code) {
                    break Ok(());
                }
            }
        }
    };

    drop(terminal);
    drop(_guard);
    result
}

/// Subscribe to the demo topic and pump decoded messages into the channel
/// the App drains each frame.
fn spawn_pubsub_pump(node: &cipfs::Node) -> Receiver<Message> {
    let (tx, rx) = channel::<Message>();
    let sub = node.subscribe("cipfs-tui").ok();
    std::thread::spawn(move || {
        if let Some(sub) = sub {
            loop {
                match sub.next(1000) {
                    Ok(Some(m)) => {
                        let from = m.from.unwrap_or_else(|| "self".into());
                        let data = String::from_utf8_lossy(&m.data).into_owned();
                        if tx.send(Message { from, data }).is_err() {
                            break;
                        }
                    }
                    Ok(None) => {}
                    Err(_) => break,
                }
            }
        }
    });
    rx
}
