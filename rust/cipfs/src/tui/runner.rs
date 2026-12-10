//! Terminal bootstrap + event loops behind `cipfs-tui` and `cipfs tui`.
//!
//! Both binaries parse their own argv (keeping `clap` optional) and hand a
//! plain [`TuiOptions`] to [`run`].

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

use super::{demo, is_ctrl_c, screenshot, App, CipfsClient, Client, Message, Tab};

const REFRESH: Duration = Duration::from_secs(2);

pub const USAGE: &str = "usage: cipfs-tui [repo-path] [--online] [--tab <1-4|name>]\n       \
                         cipfs-tui --demo [--tab <1-4|name>]\n       \
                         cipfs-tui --screenshot <dir>\n       \
                         cipfs-tui --version";

#[derive(Clone, Debug, Default)]
pub struct TuiOptions {
    /// Repo path; falls back to `IPFS_PATH` when omitted.
    pub repo: Option<PathBuf>,
    pub online: bool,
    pub demo: bool,
    pub screenshot: Option<PathBuf>,
    pub tab: Option<Tab>,
}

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

pub fn run(opts: TuiOptions) -> io::Result<()> {
    if let Some(dir) = &opts.screenshot {
        let mut app = demo::demo_app();
        if let Some(tab) = opts.tab {
            app.tab = tab;
        }
        return screenshot::write_all(dir, &mut app);
    }
    if opts.demo {
        let mut app = demo::demo_app();
        if let Some(tab) = opts.tab {
            app.tab = tab;
        }
        return run_demo(&mut app);
    }
    let repo = opts
        .repo
        .or_else(|| std::env::var_os("IPFS_PATH").map(PathBuf::from));
    let Some(repo) = repo else {
        eprintln!("{USAGE}");
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            "missing <repo-path> (or IPFS_PATH)",
        ));
    };
    run_live(&repo, opts.online, opts.tab)
}

fn run_live(repo: &std::path::Path, online: bool, tab: Option<Tab>) -> io::Result<()> {
    if !repo.is_dir() {
        crate::init_repo(repo).map_err(|e| io::Error::other(e.to_string()))?;
    }
    let repo = crate::canonical_repo_path(repo, false).map_err(|e| io::Error::other(e.to_string()))?;
    let node = crate::Node::start(&repo, online).map_err(|e| io::Error::other(e.to_string()))?;

    let msg_rx = spawn_pubsub_pump(&node);

    let client = CipfsClient::new(&node, &repo, online);
    let mut app = App::new(client.node_info());
    if let Some(tab) = tab {
        app.tab = tab;
    }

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

        terminal.draw(|f| super::draw(f, &mut app))?;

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

fn run_demo(app: &mut App) -> io::Result<()> {
    let _guard = TerminalGuard::enter()?;
    let mut terminal = Terminal::new(CrosstermBackend::new(io::stdout()))?;

    let result = loop {
        terminal.draw(|f| super::draw(f, app))?;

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
fn spawn_pubsub_pump(node: &crate::Node) -> Receiver<Message> {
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
