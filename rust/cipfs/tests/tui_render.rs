//! TestBackend render + behavior tests for the TUI (docs/PLAN_TUI.md phase 1).
//! Run with: cargo test --features tui

#![cfg(feature = "tui")]

use crossterm::event::{KeyCode, KeyEvent, KeyModifiers};
use ratatui::{backend::TestBackend, Terminal};

use cipfs::tui::{is_ctrl_c, App, Client, Message, Tab};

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
        vec!["version: 0.4.21".into(), "peer id: 12D3KooWMock".into()]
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
    assert!(
        out.contains("version: 0.4.21"),
        "node version shown:\n{out}"
    );
    assert!(
        out.contains("peer id: 12D3KooWMock"),
        "peer id shown:\n{out}"
    );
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
    assert!(
        out.contains("12D3KooWFrom: hello tui"),
        "message rendered:\n{out}"
    );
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
fn tab_selector_accepts_hotkey_numbers_and_case_insensitive_names() {
    for (raw, want) in [
        ("1", Tab::Node),
        ("node", Tab::Node),
        ("NODE", Tab::Node),
        ("2", Tab::Swarm),
        ("Swarm", Tab::Swarm),
        ("3", Tab::Pubsub),
        ("PUBSUB", Tab::Pubsub),
        ("4", Tab::Logs),
        ("Logs", Tab::Logs),
    ] {
        assert_eq!(raw.parse::<Tab>(), Ok(want), "--tab {raw}");
    }
    for bad in ["0", "5", "-1", "", "peers", "help"] {
        assert!(bad.parse::<Tab>().is_err(), "--tab {bad} must fail");
    }
}

#[test]
fn cipfs_tui_bin_tab_flag_starts_in_selected_tab_and_rejects_bad_values() {
    let bin = env!("CARGO_BIN_EXE_cipfs-tui");
    let bad = std::process::Command::new(bin)
        .args(["--demo", "--tab", "bogus"])
        .output()
        .unwrap();
    assert_eq!(bad.status.code(), Some(2));
    assert!(String::from_utf8_lossy(&bad.stderr).contains("invalid tab 'bogus'"));

    let help = std::process::Command::new(bin)
        .arg("--help")
        .output()
        .unwrap();
    assert!(help.status.success());
    assert!(String::from_utf8_lossy(&help.stdout).contains("--tab <1-4|name>"));
}

#[test]
fn ctrl_c_quits_even_over_help_overlay() {
    assert!(is_ctrl_c(&KeyEvent::new(
        KeyCode::Char('c'),
        KeyModifiers::CONTROL
    )));
    assert!(is_ctrl_c(&KeyEvent::new(
        KeyCode::Char('c'),
        KeyModifiers::CONTROL | KeyModifiers::SHIFT
    )));
    assert!(!is_ctrl_c(&KeyEvent::new(KeyCode::Char('c'), KeyModifiers::NONE)));
    assert!(!is_ctrl_c(&KeyEvent::new(
        KeyCode::Char('q'),
        KeyModifiers::CONTROL
    )));

    // Event-loop contract: is_ctrl_c short-circuits before on_key, so an
    // open help overlay cannot swallow Ctrl+C as a mere dismiss.
    let mut app = fixture_app();
    app.on_key(KeyCode::Char('?'));
    assert!(app.show_help());
    let key = KeyEvent::new(KeyCode::Char('c'), KeyModifiers::CONTROL);
    assert!(is_ctrl_c(&key) || app.on_key(key.code));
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
    assert!(
        app.on_key(crossterm::event::KeyCode::Char('q')),
        "q now quits"
    );
}

// -- logs filters (docs/PLAN_TUI.md phase 2) -------------------------------

fn log_fixture_app() -> App {
    let client = MockClient::default();
    let mut app = App::new(client.node_info());
    app.on_tick(&client);
    app.push_log("[INFO] [bitswap_network] want cid QmA".into());
    app.push_log("[INFO] [dht_serve] peer found".into());
    app.push_log("[WARN] [bitswap_network] slow peer".into());
    app.push_log("[Error][v2_listen] handshake failed".into());
    app.push_log("[DEBUG] [yamux] window update".into());
    app
}

#[test]
fn log_level_floor_hides_lower_severity() {
    let mut app = log_fixture_app();
    app.tab = Tab::Logs;
    // floor: warn -> warn+error only, 2 of 5 lines
    assert!(!app.on_key(crossterm::event::KeyCode::Char('l'))); // -> info
    assert!(!app.on_key(crossterm::event::KeyCode::Char('l'))); // -> warn
    assert_eq!(app.log_level_filter(), Some('w'));
    let vis = app.visible_logs();
    assert_eq!(vis.len(), 2, "warn+error survive:\n{vis:?}");
    assert!(vis.iter().any(|l| l.contains("slow peer")));
    assert!(vis.iter().any(|l| l.contains("handshake failed")));
    // one more: errors only
    assert!(!app.on_key(crossterm::event::KeyCode::Char('l'))); // -> error
    assert_eq!(app.visible_logs().len(), 1, "errors only");
    // and wrap back to everything
    assert!(!app.on_key(crossterm::event::KeyCode::Char('l'))); // -> all
    assert_eq!(app.log_level_filter(), None);
    assert_eq!(app.visible_logs().len(), 6, "unfiltered ring (incl. boot)");
}

#[test]
fn log_level_info_hides_debug() {
    let mut app = log_fixture_app();
    app.tab = Tab::Logs;
    assert!(!app.on_key(crossterm::event::KeyCode::Char('l'))); // info floor
    let vis = app.visible_logs();
    assert_eq!(vis.len(), 5, "debug line hidden at info floor:\n{vis:?}");
    assert!(!vis.iter().any(|l| l.contains("window update")));
}

#[test]
fn log_source_cycle_filters_by_tag() {
    let mut app = log_fixture_app();
    app.tab = Tab::Logs;
    let sources = app.log_sources();
    assert!(
        sources.contains(&"bitswap_network".to_string())
            && sources.contains(&"dht_serve".to_string())
            && sources.contains(&"v2_listen".to_string())
            && sources.contains(&"yamux".to_string()),
        "distinct tags discovered: {sources:?}"
    );
    // cycle until bitswap_network
    while app.log_source_filter() != Some("bitswap_network") {
        assert!(!app.on_key(crossterm::event::KeyCode::Char('s')));
    }
    let vis = app.visible_logs();
    assert_eq!(vis.len(), 2, "bitswap lines only:\n{vis:?}");
    assert!(vis.iter().all(|l| l.contains("bitswap_network")));
}

#[test]
fn log_follow_snaps_and_freezes_selection() {
    let mut app = log_fixture_app();
    app.tab = Tab::Logs;
    // follow on (default): selection sits on the last line
    assert!(app.log_follow());
    assert_eq!(app.selected_log(), Some("[DEBUG] [yamux] window update"));
    // f freezes; k moves selection off the tail and it stays put on new logs
    assert!(!app.on_key(crossterm::event::KeyCode::Char('f')));
    assert!(!app.on_key(crossterm::event::KeyCode::Char('k')));
    let before = app.selected_log().map(str::to_string);
    app.push_log("[INFO] [newsrc] brand new".into());
    assert_eq!(app.selected_log().map(str::to_string), before, "frozen");
    // re-enable follow: snaps to the newest line again
    assert!(!app.on_key(crossterm::event::KeyCode::Char('f')));
    assert_eq!(app.selected_log(), Some("[INFO] [newsrc] brand new"));
}

#[test]
fn logs_tab_title_shows_active_filters() {
    let mut app = log_fixture_app();
    app.tab = Tab::Logs;
    assert!(!app.on_key(crossterm::event::KeyCode::Char('l'))); // info floor
    assert!(!app.on_key(crossterm::event::KeyCode::Char('l'))); // warn
    let out = render(&mut app, 100, 24);
    assert!(
        out.contains("Logs (2/6)"),
        "filtered count in title:\n{out}"
    );
    assert!(out.contains("level>=w"), "level floor in title:\n{out}");
    assert!(out.contains("[follow]"), "follow marker:\n{out}");
}

// -- demo fixture + headless screenshot export -------------------------------

#[test]
fn demo_app_populates_every_tab() {
    let mut app = cipfs::tui::demo::demo_app();
    for (tab, needle) in [
        (Tab::Node, "relay: ws://0.0.0.0:7777"),
        (Tab::Swarm, "12D3KooWRelaySyd1"),
        (Tab::Pubsub, "relay sync converged"),
        (Tab::Logs, "[INFO] [boot]"),
    ] {
        app.tab = tab;
        let out = render(&mut app, 100, 30);
        assert!(out.contains(needle), "{tab:?} shows {needle}:\n{out}");
    }
}

#[test]
fn headless_screenshot_exports_svg_and_text_for_all_views() {
    let dir = std::env::temp_dir().join(format!("cipfs-tui-shot-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    let mut app = cipfs::tui::demo::demo_app();
    cipfs::tui::screenshot::write_all(&dir, &mut app).unwrap();
    for (name, _, _) in cipfs::tui::screenshot::VIEWS {
        let svg = std::fs::read_to_string(dir.join(format!("tui-{name}.svg"))).unwrap();
        let txt = std::fs::read_to_string(dir.join(format!("tui-{name}.txt"))).unwrap();
        assert!(svg.starts_with("<svg "), "{name} is an svg");
        assert!(svg.contains("cipfs-tui —"), "{name} has window title");
        if name != "help" {
            assert!(svg.contains("12D3KooW"), "{name} rendered demo data");
            assert!(txt.contains("12D3KooW"), "{name} text grid rendered");
        }
    }
    let help = std::fs::read_to_string(dir.join("tui-help.svg")).unwrap();
    let help_txt = std::fs::read_to_string(dir.join("tui-help.txt")).unwrap();
    assert!(help.contains("cipfs-tui keybinds"), "help overlay exported");
    assert!(help_txt.contains("press any key to dismiss"));
    let _ = std::fs::remove_dir_all(&dir);
}
