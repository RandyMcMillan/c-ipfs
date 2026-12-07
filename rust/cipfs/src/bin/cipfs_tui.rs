//! `cipfs-tui` — the ratatui dashboard over the cipfs crate (feature `tui`).
//!
//! Tabs: Node / Swarm / Pubsub / Logs. Bordered blocks throughout, tab bar,
//! tig-like keys: Tab or 1-4 switch, j/k scroll, q quit.
//!
//! Usage: cipfs-tui <repo-path> [--online]

use std::io;
use std::path::PathBuf;
use std::sync::mpsc::{channel, Receiver};
use std::time::{Duration, Instant};

use crossterm::{
    event::{self, Event, KeyCode},
    execute,
    terminal::{disable_raw_mode, enable_raw_mode, EnterAlternateScreen, LeaveAlternateScreen},
};
use ratatui::{
    backend::CrosstermBackend,
    layout::{Constraint, Layout},
    style::{Modifier, Style, Stylize},
    text::{Line, Span},
    widgets::{Block, Borders, List, ListItem, ListState, Paragraph, Tabs},
    Terminal,
};

struct App {
    tab: usize,
    node_info: Vec<String>,
    peers: Vec<String>,
    topics: Vec<String>,
    messages: Vec<String>,
    msg_state: ListState,
    logs: Vec<String>,
    log_state: ListState,
    log_seen: usize,
}

fn parse_json_strings(s: &str) -> Vec<String> {
    // arrays of strings or objects; extract quoted tokens that look useful
    let mut out = Vec::new();
    let mut cur = String::new();
    let mut inside = false;
    for ch in s.chars() {
        match ch {
            '"' => {
                if inside {
                    if !cur.is_empty() {
                        out.push(std::mem::take(&mut cur));
                    }
                }
                inside = !inside;
            }
            '\\' if inside => {}
            c if inside => cur.push(c),
            _ => {}
        }
    }
    out
}

fn main() -> io::Result<()> {
    let args: Vec<String> = std::env::args().skip(1).collect();
    if args.iter().any(|a| a == "--version") {
        println!("cipfs-tui {}", cipfs::version());
        return Ok(());
    }
    let online = args.iter().any(|a| a == "--online");
    let Some(repo) = args.iter().find(|a| !a.starts_with("--")) else {
        eprintln!("usage: cipfs-tui <repo-path> [--online]\n       cipfs-tui --version");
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

    // background pubsub pump: subscribe to a demo topic + pump messages
    let (msg_tx, msg_rx) = channel::<String>();
    let sub = node.subscribe("cipfs-tui").ok();
    std::thread::spawn(move || {
        if let Some(sub) = sub {
            loop {
                match sub.next(1000) {
                    Ok(Some(m)) => {
                        let from = m.from.unwrap_or_else(|| "self".into());
                        let body = String::from_utf8_lossy(&m.data).into_owned();
                        if msg_tx.send(format!("{from}: {body}")).is_err() {
                            break;
                        }
                    }
                    Ok(None) => {}
                    Err(_) => break,
                }
            }
        }
    });

    let mut app = App {
        tab: 0,
        node_info: vec![
            format!("version: {}", cipfs::version()),
            format!("peer id: {}", node.peer_id().unwrap_or_default()),
            format!("mode: {}", if online { "online" } else { "offline" }),
            format!("repo: {}", repo.display()),
            String::new(),
            format!("addrs: {}", node.listening_addrs().unwrap_or_default()),
        ],
        peers: Vec::new(),
        topics: vec!["cipfs-tui".into()],
        messages: Vec::new(),
        msg_state: ListState::default(),
        logs: Vec::new(),
        log_state: ListState::default(),
        log_seen: 0,
    };

    enable_raw_mode()?;
    execute!(io::stdout(), EnterAlternateScreen)?;
    let mut terminal = Terminal::new(CrosstermBackend::new(io::stdout()))?;

    let mut last_refresh = Instant::now() - Duration::from_secs(10);
    let result = loop {
        // periodic refreshes
        if last_refresh.elapsed() > Duration::from_secs(2) {
            app.peers = node
                .swarm_peers()
                .map(|s| parse_json_strings(&s))
                .unwrap_or_default();
            if let Ok(t) = node.pubsub_ls() {
                let mut topics = parse_json_strings(&t);
                if topics.is_empty() {
                    topics.push("cipfs-tui".into());
                }
                app.topics = topics;
            }
            let logs = cipfs::get_logs();
            for line in logs.lines() {
                app.logs.push(line.to_string());
            }
            let _ = app.log_seen;
            if app.logs.len() > 500 {
                let drop = app.logs.len() - 500;
                app.logs.drain(..drop);
            }
            last_refresh = Instant::now();
        }
        while let Ok(m) = msg_rx.try_recv() {
            app.messages.push(m);
            if app.messages.len() > 500 {
                app.messages.remove(0);
            }
        }

        terminal.draw(|f| draw(f, &mut app))?;

        if event::poll(Duration::from_millis(200))? {
            if let Event::Key(key) = event::read()? {
                match key.code {
                    KeyCode::Char('q') => break Ok(()),
                    KeyCode::Tab => app.tab = (app.tab + 1) % 4,
                    KeyCode::Char('1') => app.tab = 0,
                    KeyCode::Char('2') => app.tab = 1,
                    KeyCode::Char('3') => app.tab = 2,
                    KeyCode::Char('4') => app.tab = 3,
                    KeyCode::Char('j') | KeyCode::Down => match app.tab {
                        2 => {
                            let i = app.msg_state.selected().unwrap_or(0);
                            if !app.messages.is_empty() {
                                app.msg_state
                                    .select(Some((i + 1).min(app.messages.len() - 1)));
                            }
                        }
                        3 => {
                            let i = app.log_state.selected().unwrap_or(0);
                            if !app.logs.is_empty() {
                                app.log_state
                                    .select(Some((i + 1).min(app.logs.len() - 1)));
                            }
                        }
                        _ => {}
                    },
                    KeyCode::Char('k') | KeyCode::Up => match app.tab {
                        2 => {
                            let i = app.msg_state.selected().unwrap_or(0);
                            app.msg_state.select(Some(i.saturating_sub(1)));
                        }
                        3 => {
                            let i = app.log_state.selected().unwrap_or(0);
                            app.log_state.select(Some(i.saturating_sub(1)));
                        }
                        _ => {}
                    },
                    _ => {}
                }
            }
        }
    };

    disable_raw_mode()?;
    execute!(io::stdout(), LeaveAlternateScreen)?;
    let _ = node.stop();
    result
}

fn draw(f: &mut ratatui::Frame, app: &mut App) {
    let chunks = Layout::vertical([Constraint::Length(3), Constraint::Min(1)]).split(f.area());
    let tabs = Tabs::new(vec!["Node", "Swarm", "Pubsub", "Logs"])
        .block(
            Block::default()
                .borders(Borders::ALL)
                .title(" cipfs-tui — Tab/1-4 switch, j/k scroll, q quit "),
        )
        .select(app.tab)
        .highlight_style(Style::default().add_modifier(Modifier::BOLD).cyan());
    f.render_widget(tabs, chunks[0]);

    match app.tab {
        0 => {
            let text: Vec<Line> = app.node_info.iter().map(|l| Line::from(l.clone())).collect();
            f.render_widget(
                Paragraph::new(text).block(Block::default().borders(Borders::ALL).title(" Node ")),
                chunks[1],
            );
        }
        1 => {
            let items: Vec<ListItem> = if app.peers.is_empty() {
                vec![ListItem::new("(no peers)".dark_gray())]
            } else {
                app.peers.iter().map(|p| ListItem::new(p.clone())).collect()
            };
            f.render_widget(
                List::new(items).block(
                    Block::default()
                        .borders(Borders::ALL)
                        .title(format!(" Swarm ({}) ", app.peers.len())),
                ),
                chunks[1],
            );
        }
        2 => {
            let cols =
                Layout::horizontal([Constraint::Length(24), Constraint::Min(1)]).split(chunks[1]);
            let topics: Vec<ListItem> =
                app.topics.iter().map(|t| ListItem::new(t.clone())).collect();
            f.render_widget(
                List::new(topics).block(
                    Block::default().borders(Borders::ALL).title(" Topics "),
                ),
                cols[0],
            );
            let msgs: Vec<ListItem> = if app.messages.is_empty() {
                vec![ListItem::new("(no messages — publish with: ipfs pubsub pub cipfs-tui ...)".dark_gray())]
            } else {
                app.messages.iter().map(|m| ListItem::new(Line::from(vec![
                    Span::raw(m.clone()),
                ]))).collect()
            };
            f.render_stateful_widget(
                List::new(msgs)
                    .block(Block::default().borders(Borders::ALL).title(" Messages "))
                    .highlight_style(Style::default().add_modifier(Modifier::REVERSED)),
                cols[1],
                &mut app.msg_state,
            );
        }
        _ => {
            let items: Vec<ListItem> = app.logs.iter().map(|l| ListItem::new(l.clone())).collect();
            f.render_stateful_widget(
                List::new(items)
                    .block(Block::default().borders(Borders::ALL).title(" Logs "))
                    .highlight_style(Style::default().add_modifier(Modifier::REVERSED)),
                chunks[1],
                &mut app.log_state,
            );
        }
    }
}
