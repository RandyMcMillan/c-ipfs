//! Data plumbing for the TUI (docs/PLAN_TUI.md phase 1).
//!
//! `Client` abstracts where tab data comes from so the App is testable
//! with a mock and the real path (the cipfs crate FFI) stays thin. The
//! pubsub message stream stays channel-fed from the binary's pump thread;
//! tests push messages directly into the App.

/// One pubsub message, decoded from the crate's Subscription.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Message {
    pub from: String,
    pub data: String,
}

impl Message {
    pub fn render(&self) -> String {
        format!("{}: {}", self.from, self.data)
    }
}

/// The polled data source behind the dashboard tabs.
pub trait Client {
    /// Static node identity block (version, peer id, mode, repo, addrs).
    fn node_info(&self) -> Vec<String>;
    /// Connected swarm peers, one display string each.
    fn peers(&self) -> Vec<String>;
    /// Subscribed pubsub topics.
    fn topics(&self) -> Vec<String>;
    /// Log lines emitted since the last poll (the crate drains on read).
    fn poll_logs(&self) -> Vec<String>;
    /// Process-global v2 wire counters: (bytes in, bytes out), cumulative.
    fn bw_totals(&self) -> (u64, u64);
}

/// Real client over an in-process `cipfs::Node`.
pub struct CipfsClient<'a> {
    node: &'a crate::Node,
    repo_display: String,
    online: bool,
}

/// JSON-array-of-strings/objects scrape: pulls every quoted token.
/// Peers/topics arrive as kubo-shaped JSON; the TUI shows raw tokens.
fn parse_json_strings(s: &str) -> Vec<String> {
    let mut out = Vec::new();
    let mut cur = String::new();
    let mut inside = false;
    for ch in s.chars() {
        match ch {
            '"' => {
                if inside && !cur.is_empty() {
                    out.push(std::mem::take(&mut cur));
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

impl<'a> CipfsClient<'a> {
    pub fn new(node: &'a crate::Node, repo: &std::path::Path, online: bool) -> Self {
        CipfsClient {
            node,
            repo_display: repo.display().to_string(),
            online,
        }
    }
}

impl Client for CipfsClient<'_> {
    fn node_info(&self) -> Vec<String> {
        vec![
            format!("version: {}", crate::version()),
            format!("peer id: {}", self.node.peer_id().unwrap_or_default()),
            format!("mode: {}", if self.online { "online" } else { "offline" }),
            format!("repo: {}", self.repo_display),
            String::new(),
            format!("addrs: {}", self.node.listening_addrs().unwrap_or_default()),
        ]
    }

    fn peers(&self) -> Vec<String> {
        self.node
            .swarm_peers()
            .map(|s| parse_json_strings(&s))
            .unwrap_or_default()
    }

    fn topics(&self) -> Vec<String> {
        let mut topics = self
            .node
            .pubsub_ls()
            .map(|t| parse_json_strings(&t))
            .unwrap_or_default();
        if topics.is_empty() {
            topics.push("cipfs-tui".into());
        }
        topics
    }

    fn poll_logs(&self) -> Vec<String> {
        crate::get_logs().lines().map(|l| l.to_string()).collect()
    }

    fn bw_totals(&self) -> (u64, u64) {
        crate::bw_totals()
    }
}
