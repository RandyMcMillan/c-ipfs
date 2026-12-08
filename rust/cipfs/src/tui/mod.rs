//! The cipfs-tui application state + renderer (docs/PLAN_TUI.md phase 1).
//!
//! Everything that decides WHAT is shown lives here, in the library, so
//! tests can drive it with a `TestBackend` and a mock client (see
//! tests/tui_render.rs). The binary (src/bin/cipfs_tui.rs) is a thin shell:
//! terminal bootstrap, the pubsub pump thread, and the event loop calling
//! `App::on_key` / `App::on_tick` / `draw`.

mod client;

pub use client::{CipfsClient, Client, Message};

use std::collections::VecDeque;

use ratatui::{
    layout::{Constraint, Layout},
    style::{Modifier, Style, Stylize},
    text::{Line, Span},
    widgets::{Block, Borders, List, ListItem, ListState, Paragraph, Tabs},
};

const RING_CAP: usize = 500;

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
        }
    }

    /// One polling round against the data source. Called by the binary's
    /// event loop every refresh tick; tests call it against a MockClient.
    pub fn on_tick(&mut self, client: &impl Client) {
        self.peers = client.peers();
        self.topics = client.topics();
        for line in client.poll_logs() {
            push_ring(&mut self.logs, line);
        }
    }

    /// Feed one pubsub message (the binary's pump thread owns the wire).
    pub fn push_message(&mut self, m: &Message) {
        push_ring(&mut self.messages, m.render());
    }

    /// Feed raw log lines (tests; the real path is on_tick's poll_logs).
    pub fn push_log(&mut self, line: String) {
        push_ring(&mut self.logs, line);
    }

    /// Handle one key press. Returns true when the app should quit.
    pub fn on_key(&mut self, code: crossterm::event::KeyCode) -> bool {
        use crossterm::event::KeyCode;
        match code {
            KeyCode::Char('q') => return true,
            KeyCode::Tab => self.tab = self.tab.next(),
            KeyCode::Char('1') => self.tab = Tab::Node,
            KeyCode::Char('2') => self.tab = Tab::Swarm,
            KeyCode::Char('3') => self.tab = Tab::Pubsub,
            KeyCode::Char('4') => self.tab = Tab::Logs,
            KeyCode::Char('j') | KeyCode::Down => self.scroll(1),
            KeyCode::Char('k') | KeyCode::Up => self.scroll(-1),
            _ => {}
        }
        false
    }

    fn scroll(&mut self, delta: i32) {
        match self.tab {
            Tab::Pubsub => scroll_list(&mut self.msg_state, &self.messages, delta),
            Tab::Logs => scroll_list(&mut self.log_state, &self.logs, delta),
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

    pub fn selected_message(&self) -> Option<&str> {
        self.msg_state
            .selected()
            .and_then(|i| self.messages.get(i))
            .map(String::as_str)
    }

    pub fn selected_log(&self) -> Option<&str> {
        self.log_state
            .selected()
            .and_then(|i| self.logs.get(i))
            .map(String::as_str)
    }
}

fn scroll_list<T>(state: &mut ListState, items: &VecDeque<T>, delta: i32) {
    if items.is_empty() {
        state.select(None);
        return;
    }
    let cur = state.selected().unwrap_or(0) as i32;
    let next = if delta >= 0 {
        (cur + delta).min(items.len() as i32 - 1)
    } else {
        (cur + delta).max(0)
    };
    state.select(Some(next as usize));
}

pub fn draw(f: &mut ratatui::Frame, app: &mut App) {
    let chunks = Layout::vertical([Constraint::Length(3), Constraint::Min(1)]).split(f.area());
    let tabs = Tabs::new(Tab::ALL.iter().map(|t| t.label()).collect::<Vec<_>>())
        .block(
            Block::default()
                .borders(Borders::ALL)
                .title(" cipfs-tui — Tab/1-4 switch, j/k scroll, q quit "),
        )
        .select(app.tab.index())
        .highlight_style(Style::default().add_modifier(Modifier::BOLD).cyan());
    f.render_widget(tabs, chunks[0]);

    match app.tab {
        Tab::Node => {
            let text: Vec<Line> = app.node_info.iter().map(|l| Line::from(l.clone())).collect();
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
            let topics: Vec<ListItem> =
                app.topics.iter().map(|t| ListItem::new(t.clone())).collect();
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
