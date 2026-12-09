//! TestBackend render + behavior tests for the TUI (docs/PLAN_TUI.md phase 1).
//! Run with: cargo test --features tui

#![cfg(feature = "tui")]

use ratatui::{backend::TestBackend, Terminal};

use cipfs::tui::{App, Client, Message, Tab};

/// MockClient mirrors the (crate-private) mock in the lib; keeping a local
/// copy here lets the tests exercise the public surface only.
struct MockClient {
    peers: Vec<String>,
    topics: Vec<String>,
    logs: Vec<String>,
    bw: (u64, u64),
}

impl Client for MockClient {
    fn node_info(&self) -> Vec<String> {
        vec!["version: 0.4.4".into(), "peer id: 12D3KooWMock".into()]
    }
    fn peers(&self) -> Vec<String> {
        self.peers.clone()
    }
    fn topics(&self) -> Vec<String> {
        self.topics.clone()
    }
    fn poll_logs(&self) -> Vec<String> {
        self.logs.clone()
    }
    fn bw_totals(&self) -> (u64, u64) {
        self.bw
    }
}

impl Default for MockClient {
    fn default() -> Self {
        MockClient {
            peers: vec![
                "12D3KooWPeerA /ip4/10.0.0.1/tcp/4001".into(),
                "12D3KooWPeerB /ip4/10.0.0.2/tcp/4001".into(),
            ],
            topics: vec!["cipfs-tui".into(), "test-topic".into()],
            logs: vec!["[INFO] boot".into()],
            bw: (1536, 2048),
        }
    }
}

fn render(app: &mut App, w: u16, h: u16) -> String {
    let backend = TestBackend::new(w, h);
    let mut terminal = Terminal::new(backend).unwrap();
    terminal.draw(|f| cipfs::tui::draw(f, app)).unwrap();
    // Buffer has no Display; join every cell's symbol into one string.
    terminal
        .backend()
        .buffer()
        .content()
        .iter()
        .map(|c| c.symbol())
        .collect()
}

fn fixture_app() -> App {
    let client = MockClient::default();
    let mut app = App::new(client.node_info());
    app.on_tick(&client);
    app
}

#[test]
fn node_tab_renders_identity() {
    let mut app = fixture_app();
    app.tab = Tab::Node;
    let out = render(&mut app, 80, 24);
    assert!(out.contains("version: 0.4.4"), "node version shown:\n{out}");
    assert!(out.contains("peer id: 12D3KooWMock"), "peer id shown:\n{out}");
    assert!(out.contains(" Node "), "node block titled:\n{out}");
}

#[test]
fn swarm_tab_lists_peers_with_count() {
    let mut app = fixture_app();
    app.tab = Tab::Swarm;
    let out = render(&mut app, 80, 24);
    assert!(out.contains("Swarm (2)"), "peer count in title:\n{out}");
    assert!(out.contains("12D3KooWPeerA"), "peer A listed:\n{out}");
    assert!(out.contains("12D3KooWPeerB"), "peer B listed:\n{out}");
}

#[test]
fn swarm_empty_state() {
    let client = MockClient {
        peers: vec![],
        ..Default::default()
    };
    let mut app = App::new(vec![]);
    app.tab = Tab::Swarm;
    app.on_tick(&client);
    let out = render(&mut app, 80, 24);
    assert!(out.contains("(no peers)"), "empty hint:\n{out}");
}

#[test]
fn pubsub_tab_shows_topics_and_messages() {
    let mut app = fixture_app();
    app.tab = Tab::Pubsub;
    app.push_message(&Message {
        from: "12D3KooWFrom".into(),
        data: "hello tui".into(),
    });
    let out = render(&mut app, 80, 24);
    assert!(out.contains("cipfs-tui"), "topic listed:\n{out}");
    assert!(out.contains("12D3KooWFrom: hello tui"), "message rendered:\n{out}");
}

#[test]
fn logs_tab_shows_polled_lines() {
    let mut app = fixture_app();
    app.tab = Tab::Logs;
    let out = render(&mut app, 80, 24);
    assert!(out.contains("[INFO] boot"), "log line rendered:\n{out}");
}

#[test]
fn key_navigation_tabs_and_quit() {
    let mut app = fixture_app();
    assert_eq!(app.tab, Tab::Node);
    assert!(!app.on_key(crossterm::event::KeyCode::Tab));
    assert_eq!(app.tab, Tab::Swarm);
    assert!(!app.on_key(crossterm::event::KeyCode::Char('3')));
    assert_eq!(app.tab, Tab::Pubsub);
    assert!(!app.on_key(crossterm::event::KeyCode::Char('4')));
    assert_eq!(app.tab, Tab::Logs);
    assert!(app.on_key(crossterm::event::KeyCode::Char('q')), "q quits");
}

#[test]
fn scroll_selects_messages_and_bounds() {
    let mut app = fixture_app();
    app.tab = Tab::Pubsub;
    for i in 0..5 {
        app.push_message(&Message {
            from: "peer".into(),
            data: format!("m{i}"),
        });
    }
    for _ in 0..10 {
        assert!(!app.on_key(crossterm::event::KeyCode::Char('j')));
    }
    assert_eq!(app.selected_message(), Some("peer: m4"), "clamped at last");
    for _ in 0..10 {
        assert!(!app.on_key(crossterm::event::KeyCode::Char('k')));
    }
    assert_eq!(app.selected_message(), Some("peer: m0"), "clamped at first");
}

#[test]
fn ring_buffers_cap_at_500() {
    let mut app = fixture_app();
    for i in 0..600 {
        app.push_message(&Message {
            from: "p".into(),
            data: format!("{i}"),
        });
    }
    assert_eq!(app.messages().len(), 500, "messages capped");
    assert_eq!(app.messages().front().map(String::as_str), Some("p: 100"));
    for i in 0..600 {
        app.push_log(format!("l{i}"));
    }
    assert_eq!(app.logs().len(), 500, "logs capped");
    assert_eq!(app.logs().front().map(String::as_str), Some("l100"));
}

#[test]
fn node_tab_shows_wire_counters() {
    let mut app = fixture_app();
    app.tab = Tab::Node;
    assert_eq!(app.bw_totals(), (1536, 2048), "mock counters flow");
    let out = render(&mut app, 80, 24);
    assert!(out.contains("net in:"), "net-in row:\n{out}");
    assert!(out.contains("1.5 KiB"), "human-readable in:\n{out}");
    assert!(out.contains("net out:"), "net-out row:\n{out}");
    assert!(out.contains("2.0 KiB"), "human-readable out:\n{out}");
}

#[test]
fn help_overlay_toggles_and_consumes_keys() {
    let mut app = fixture_app();
    assert!(!app.show_help());
    assert!(!app.on_key(crossterm::event::KeyCode::Char('?')));
    assert!(app.show_help(), "? opens the overlay");
    let out = render(&mut app, 80, 24);
    assert!(out.contains("cipfs-tui keybinds"), "help title:\n{out}");
    assert!(out.contains("Tab / 1-4"), "bindings listed:\n{out}");
    // q while the overlay is up dismisses, does NOT quit
    assert!(!app.on_key(crossterm::event::KeyCode::Char('q')));
    assert!(!app.show_help(), "overlay dismissed");
    assert!(app.on_key(crossterm::event::KeyCode::Char('q')), "q now quits");
}
