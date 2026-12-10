//! The cipfs-tui application state + renderer (docs/PLAN_TUI.md phase 1).
//!
//! Everything that decides WHAT is shown lives here, in the library, so
//! tests can drive it with a `TestBackend` and a mock client (see
//! tests/tui_render.rs). The binary (src/bin/cipfs_tui.rs) is a thin shell:
//! terminal bootstrap, the pubsub pump thread, and the event loop calling
//! `App::on_key` / `App::on_tick` / `draw`.

mod client;
pub mod demo;
mod runner;
pub mod screenshot;

pub use client::{CipfsClient, Client, Message};
pub use runner::{run, TuiOptions, USAGE};

use std::collections::VecDeque;

use ratatui::{
    layout::{Constraint, Layout},
    style::{Modifier, Style, Stylize},
    text::{Line, Span},
    widgets::{Block, Borders, List, ListItem, ListState, Paragraph, Tabs},
};

const RING_CAP: usize = 500;

/// True for Ctrl+C. Raw mode disables the terminal driver's SIGINT, so the
/// event loops must check this on the full `KeyEvent` before `App::on_key`.
pub fn is_ctrl_c(key: &crossterm::event::KeyEvent) -> bool {
    key.modifiers.contains(crossterm::event::KeyModifiers::CONTROL)
        && key.code == crossterm::event::KeyCode::Char('c')
}

/// Ring buffer with a hard cap; oldest drops first.
fn push_ring<T>(ring: &mut VecDeque<T>, item: T) {
    if ring.len() >= RING_CAP {
        ring.pop_front();
    }
    ring.push_back(item);
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Tab {
    Node,
    Swarm,
    Pubsub,
    Logs,
}

impl Tab {
    pub const ALL: [Tab; 4] = [Tab::Node, Tab::Swarm, Tab::Pubsub, Tab::Logs];

    pub fn label(self) -> &'static str {
        match self {
            Tab::Node => "Node",
            Tab::Swarm => "Swarm",
            Tab::Pubsub => "Pubsub",
            Tab::Logs => "Logs",
        }
    }

    fn next(self) -> Tab {
        match self {
            Tab::Node => Tab::Swarm,
            Tab::Swarm => Tab::Pubsub,
            Tab::Pubsub => Tab::Logs,
            Tab::Logs => Tab::Node,
        }
    }

    fn index(self) -> usize {
        match self {
            Tab::Node => 0,
            Tab::Swarm => 1,
            Tab::Pubsub => 2,
            Tab::Logs => 3,
        }
    }

    /// Parse a `--tab` selector: `1`..`4` (matching the hotkeys) or a
    /// case-insensitive tab name (`node`, `swarm`, `pubsub`, `logs`).
    pub fn from_arg(s: &str) -> Option<Tab> {
        match s.trim().to_ascii_lowercase().as_str() {
            "1" | "node" => Some(Tab::Node),
            "2" | "swarm" => Some(Tab::Swarm),
            "3" | "pubsub" => Some(Tab::Pubsub),
            "4" | "logs" => Some(Tab::Logs),
            _ => None,
        }
    }
}

impl std::str::FromStr for Tab {
    type Err = String;

    fn from_str(s: &str) -> Result<Self, Self::Err> {
        Tab::from_arg(s).ok_or_else(|| {
            format!("invalid tab '{s}' (expected 1-4 or node, swarm, pubsub, logs)")
        })
    }
}

impl std::fmt::Display for Tab {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str(self.label())
    }
}

pub struct App {
    pub tab: Tab,
    node_info: Vec<String>,
    peers: Vec<String>,
    topics: Vec<String>,
    messages: VecDeque<String>,
    msg_state: ListState,
    logs: VecDeque<String>,
    log_state: ListState,
    /// Log severity filter: None shows everything, else minimum severity
    /// ('i' info+, 'w' warn+, 'e' error) — lines below the floor are hidden.
    log_level: Option<char>,
    /// Log source ([tag]) filter; None = all sources seen in the ring.
    log_source: Option<String>,
    /// Follow mode: selection snaps to the newest line on arrival.
    log_follow: bool,
    /// Process-global wire counters (yamux payload bytes), last poll.
    bw_in: u64,
    bw_out: u64,
    /// `?` keybind help overlay.
    show_help: bool,
}

/// Severity floor rank for the level cycle: d(EBUG) < i < w < e.
/// The floor filter keeps lines with rank >= floor rank.
fn level_rank(c: char) -> u8 {
    match c {
        'e' => 3,
        'w' => 2,
        'i' => 1,
        _ => 0, // 'd' debug/trace sit below the info floor
    }
}

/// Best-effort severity classification of one log line: the first
/// level-looking [TAG] wins, defaulting to info. Our emitters use
/// `[INFO]`, `[WARN]`, `[Error]`, `[DEBUG]` (DBG_SCOPE) among others.
fn log_level(line: &str) -> char {
    let up = line.to_ascii_uppercase();
    for tag in [
        "[FATAL", "[ERROR", "[ERR]", "[WARN", "[DEBUG", "[TRACE", "[INFO",
    ] {
        if up.contains(tag) {
            return match tag {
                "[FATAL" | "[ERROR" | "[ERR]" => 'e',
                "[WARN" => 'w',
                "[DEBUG" | "[TRACE" => 'd',
                _ => 'i',
            };
        }
    }
    'i'
}

/// Best-effort source tag: the first bracketed token that is not a
/// pure level word (level words carry no routing information).
fn log_source(line: &str) -> Option<String> {
    let open = line.find('[')?;
    let close = line[open..].find(']')? + open;
    let tag = &line[open + 1..close];
    if tag.is_empty() {
        return None;
    }
    let up = tag.to_ascii_uppercase();
    let is_level = matches!(up.as_str(), "INFO" | "INFORMATION")
        || up.starts_with("WARN")
        || up.starts_with("ERR")
        || up.starts_with("FATAL")
        || up.starts_with("DEBUG")
        || up.starts_with("TRACE");
    if is_level {
        // skip the level tag, look for a source tag after it
        log_source(&line[close + 1..])
    } else {
        Some(tag.to_string())
    }
}

fn human_bytes(n: u64) -> String {
    const UNITS: [&str; 5] = ["B", "KiB", "MiB", "GiB", "TiB"];
    let mut v = n as f64;
    let mut u = 0;
    while v >= 1024.0 && u < UNITS.len() - 1 {
        v /= 1024.0;
        u += 1;
    }
    if u == 0 {
        format!("{} {}", n, UNITS[0])
    } else {
        format!("{:.1} {}", v, UNITS[u])
    }
}

impl App {
    pub fn new(node_info: Vec<String>) -> Self {
        App {
            tab: Tab::Node,
            node_info,
            peers: Vec::new(),
            topics: vec!["cipfs-tui".into()],
            messages: VecDeque::new(),
            msg_state: ListState::default(),
            logs: VecDeque::new(),
            log_state: ListState::default(),
            log_level: None,
            log_source: None,
            log_follow: true,
            bw_in: 0,
            bw_out: 0,
            show_help: false,
        }
    }

    /// One polling round against the data source. Called by the binary's
    /// event loop every refresh tick; tests call it against a MockClient.
    pub fn on_tick(&mut self, client: &impl Client) {
        self.peers = client.peers();
        self.topics = client.topics();
        let (bin, bout) = client.bw_totals();
        self.bw_in = bin;
        self.bw_out = bout;
        for line in client.poll_logs() {
            push_ring(&mut self.logs, line);
        }
        self.sync_log_follow();
    }

    /// Follow mode: snap the log selection to the newest visible line.
    /// Called after any log append (tick poll or test push).
    fn sync_log_follow(&mut self) {
        if !self.log_follow {
            return;
        }
        let last = self.visible_logs().len().checked_sub(1);
        self.log_state.select(last);
    }

    /// The log lines passing the active level/source filters, in order.
    pub fn visible_logs(&self) -> Vec<&String> {
        self.logs
            .iter()
            .filter(|l| {
                let lvl_ok = match self.log_level {
                    None => true,
                    Some(f) => level_rank(log_level(l)) >= level_rank(f),
                };
                let src_ok = match &self.log_source {
                    None => true,
                    Some(s) => log_source(l).as_deref() == Some(s.as_str()),
                };
                lvl_ok && src_ok
            })
            .collect()
    }

    /// Distinct source tags currently in the ring, sorted (cycle order).
    pub fn log_sources(&self) -> Vec<String> {
        let mut v: Vec<String> = self
            .logs
            .iter()
            .filter_map(|l| log_source(l))
            .collect::<std::collections::BTreeSet<_>>()
            .into_iter()
            .collect();
        v.sort();
        v
    }

    pub fn log_level_filter(&self) -> Option<char> {
        self.log_level
    }

    pub fn log_source_filter(&self) -> Option<&str> {
        self.log_source.as_deref()
    }

    pub fn log_follow(&self) -> bool {
        self.log_follow
    }

    /// Feed one pubsub message (the binary's pump thread owns the wire).
    pub fn push_message(&mut self, m: &Message) {
        push_ring(&mut self.messages, m.render());
    }

    /// Feed raw log lines (tests; the real path is on_tick's poll_logs).
    pub fn push_log(&mut self, line: String) {
        push_ring(&mut self.logs, line);
        self.sync_log_follow();
    }

    /// Handle one key press. Returns true when the app should quit.
    /// Callers must check [`is_ctrl_c`] on the full `KeyEvent` first:
    /// raw mode disables the terminal's SIGINT, and Ctrl+C quits even when
    /// the help overlay would otherwise consume the key.
    pub fn on_key(&mut self, code: crossterm::event::KeyCode) -> bool {
        use crossterm::event::KeyCode;
        if self.show_help {
            // any key dismisses the overlay (q included — it is consumed
            // by the overlay, not a quit, so help cannot accidentally kill)
            self.show_help = false;
            return false;
        }
        match code {
            KeyCode::Char('q') => return true,
            KeyCode::Char('?') => self.show_help = true,
            KeyCode::Tab => self.tab = self.tab.next(),
            KeyCode::Char('1') => self.tab = Tab::Node,
            KeyCode::Char('2') => self.tab = Tab::Swarm,
            KeyCode::Char('3') => self.tab = Tab::Pubsub,
            KeyCode::Char('4') => self.tab = Tab::Logs,
            KeyCode::Char('j') | KeyCode::Down => self.scroll(1),
            KeyCode::Char('k') | KeyCode::Up => self.scroll(-1),
            // logs tab: l cycles the severity floor, s cycles the source
            // tag, f toggles follow (freezes the selection for j/k)
            KeyCode::Char('l') if self.tab == Tab::Logs => self.cycle_log_level(),
            KeyCode::Char('s') if self.tab == Tab::Logs => self.cycle_log_source(),
            KeyCode::Char('f') if self.tab == Tab::Logs => {
                self.log_follow = !self.log_follow;
                self.sync_log_follow();
            }
            _ => {}
        }
        false
    }

    fn cycle_log_level(&mut self) {
        self.log_level = match self.log_level {
            None => Some('i'),
            Some('i') => Some('w'),
            Some('w') => Some('e'),
            _ => None,
        };
        self.sync_log_follow();
    }

    fn cycle_log_source(&mut self) {
        let sources = self.log_sources();
        self.log_source = match &self.log_source {
            None if sources.is_empty() => None,
            None => Some(sources[0].clone()),
            Some(cur) => {
                let pos = sources.iter().position(|s| s == cur);
                match pos {
                    Some(i) if i + 1 < sources.len() => Some(sources[i + 1].clone()),
                    _ => None, // wrap back to all
                }
            }
        };
        self.sync_log_follow();
    }

    fn scroll(&mut self, delta: i32) {
        match self.tab {
            Tab::Pubsub => scroll_list(&mut self.msg_state, self.messages.len(), delta),
            Tab::Logs => {
                let len = self.visible_logs().len();
                scroll_list(&mut self.log_state, len, delta)
            }
            _ => {}
        }
    }

    // -- render-time accessors (tests assert on what these feed) ----------

    pub fn peers(&self) -> &[String] {
        &self.peers
    }

    pub fn topics(&self) -> &[String] {
        &self.topics
    }

    pub fn messages(&self) -> &VecDeque<String> {
        &self.messages
    }

    pub fn logs(&self) -> &VecDeque<String> {
        &self.logs
    }

    pub fn bw_totals(&self) -> (u64, u64) {
        (self.bw_in, self.bw_out)
    }

    pub fn show_help(&self) -> bool {
        self.show_help
    }

    pub fn selected_message(&self) -> Option<&str> {
        self.msg_state
            .selected()
            .and_then(|i| self.messages.get(i))
            .map(String::as_str)
    }

    pub fn selected_log(&self) -> Option<&str> {
        let visible = self.visible_logs();
        self.log_state
            .selected()
            .and_then(|i| visible.get(i))
            .map(|s| s.as_str())
    }
}

fn scroll_list(state: &mut ListState, len: usize, delta: i32) {
    if len == 0 {
        state.select(None);
        return;
    }
    let cur = state.selected().unwrap_or(0) as i32;
    let next = if delta >= 0 {
        (cur + delta).min(len as i32 - 1)
    } else {
        (cur + delta).max(0)
    };
    state.select(Some(next as usize));
}

/// Centered percentage rect for modal overlays.
fn centered_rect(pct_w: u16, pct_h: u16, area: ratatui::layout::Rect) -> ratatui::layout::Rect {
    let vert = Layout::vertical([
        Constraint::Percentage((100 - pct_h) / 2),
        Constraint::Percentage(pct_h),
        Constraint::Percentage((100 - pct_h) / 2),
    ])
    .split(area);
    Layout::horizontal([
        Constraint::Percentage((100 - pct_w) / 2),
        Constraint::Percentage(pct_w),
        Constraint::Percentage((100 - pct_w) / 2),
    ])
    .split(vert[1])[1]
}

pub fn draw(f: &mut ratatui::Frame, app: &mut App) {
    let chunks = Layout::vertical([Constraint::Length(3), Constraint::Min(1)]).split(f.area());
    let tabs = Tabs::new(Tab::ALL.iter().map(|t| t.label()).collect::<Vec<_>>())
        .block(
            Block::default()
                .borders(Borders::ALL)
                .title(" cipfs-tui — Tab/1-4 switch, j/k scroll, ? help, q quit "),
        )
        .select(app.tab.index())
        .highlight_style(Style::default().add_modifier(Modifier::BOLD).cyan());
    f.render_widget(tabs, chunks[0]);

    if app.show_help {
        let help = [
            "cipfs-tui keybinds",
            "",
            "  Tab / 1-4   switch tabs (Node / Swarm / Pubsub / Logs)",
            "  j / k       scroll the active list (messages, logs)",
            "  l / s / f   logs: level floor / source tag / follow",
            "  ?           toggle this help",
            "  q / Ctrl+C  quit",
            "",
            "press any key to dismiss",
        ]
        .join("\n");
        let area = centered_rect(60, 40, f.area());
        f.render_widget(ratatui::widgets::Clear, area);
        f.render_widget(
            Paragraph::new(help).block(Block::default().borders(Borders::ALL).title(" Help ")),
            area,
        );
        return;
    }

    match app.tab {
        Tab::Node => {
            let (bin, bout) = app.bw_totals();
            let mut text: Vec<Line> = app
                .node_info
                .iter()
                .map(|l| Line::from(l.clone()))
                .collect();
            text.push(Line::from(""));
            text.push(Line::from(vec![
                Span::styled("net in:  ", Style::default().dark_gray()),
                Span::raw(human_bytes(bin)),
            ]));
            text.push(Line::from(vec![
                Span::styled("net out: ", Style::default().dark_gray()),
                Span::raw(human_bytes(bout)),
            ]));
            f.render_widget(
                Paragraph::new(text).block(Block::default().borders(Borders::ALL).title(" Node ")),
                chunks[1],
            );
        }
        Tab::Swarm => {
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
        Tab::Pubsub => {
            let cols =
                Layout::horizontal([Constraint::Length(24), Constraint::Min(1)]).split(chunks[1]);
            let topics: Vec<ListItem> = app
                .topics
                .iter()
                .map(|t| ListItem::new(t.clone()))
                .collect();
            f.render_widget(
                List::new(topics).block(Block::default().borders(Borders::ALL).title(" Topics ")),
                cols[0],
            );
            let msgs: Vec<ListItem> = if app.messages.is_empty() {
                vec![ListItem::new(
                    "(no messages — publish with: ipfs pubsub pub cipfs-tui ...)".dark_gray(),
                )]
            } else {
                app.messages
                    .iter()
                    .map(|m| ListItem::new(Line::from(vec![Span::raw(m.clone())])))
                    .collect()
            };
            f.render_stateful_widget(
                List::new(msgs)
                    .block(Block::default().borders(Borders::ALL).title(" Messages "))
                    .highlight_style(Style::default().add_modifier(Modifier::REVERSED)),
                cols[1],
                &mut app.msg_state,
            );
        }
        Tab::Logs => {
            // clone the filtered view: the ring and the filter accessors
            // borrow `app`, and the stateful render needs `&mut` for selection
            let visible: Vec<String> = app.visible_logs().into_iter().cloned().collect();
            let mut title = format!(" Logs ({}/{}) ", visible.len(), app.logs.len());
            if let Some(l) = app.log_level_filter() {
                title.push_str(&format!("level>={} ", l));
            }
            if let Some(s) = app.log_source_filter() {
                title.push_str(&format!("src={} ", s));
            }
            if app.log_follow() {
                title.push_str("[follow] ");
            }
            let items: Vec<ListItem> = if visible.is_empty() {
                vec![ListItem::new("(no matching logs)".dark_gray())]
            } else {
                visible.iter().map(|l| ListItem::new(l.clone())).collect()
            };
            f.render_stateful_widget(
                List::new(items)
                    .block(Block::default().borders(Borders::ALL).title(title))
                    .highlight_style(Style::default().add_modifier(Modifier::REVERSED)),
                chunks[1],
                &mut app.log_state,
            );
        }
    }
}
