//! `clap` definition for the `cipfs` binary (feature `cli`).
//!
//! Kept in the bin target so the library never depends on `clap`. Positional
//! and flag shapes match the pre-clap CLI (and `tests/alignment.rs`).

use std::path::PathBuf;

use clap::{Args, Parser, Subcommand};

#[derive(Debug, Parser)]
#[command(
    name = "cipfs",
    version = cipfs::version(),
    about = "c-ipfs CLI subset (Rust, via libipfs.a)",
    after_help = "repo-path falls back to the IPFS_PATH env var (kubo convention)."
)]
pub struct Cli {
    #[command(subcommand)]
    pub command: Commands,
}

#[derive(Debug, Subcommand)]
pub enum Commands {
    /// Print the c-ipfs version (first line aligned with C `c-ipfs version`)
    Version,
    /// Initialize an IPFS repo
    Init {
        /// Repo path (falls back to IPFS_PATH)
        repo: Option<PathBuf>,
    },
    /// Print the node's peer id (starts an offline node)
    Id {
        /// Repo path (falls back to IPFS_PATH)
        repo: Option<PathBuf>,
    },
    /// Add a file and print its CID: `cipfs add [<repo>] <file>` (1 arg uses IPFS_PATH)
    Add {
        /// `[<repo-path>] <file>`
        #[arg(required = true, num_args = 1..=2, value_names = ["REPO", "FILE"])]
        args: Vec<PathBuf>,
    },
    /// Print the raw bytes of an IPFS object: `cipfs cat [<repo>] <cid>` (1 arg uses IPFS_PATH)
    Cat {
        /// `[<repo-path>] <cid>`
        #[arg(required = true, num_args = 1..=2, value_names = ["REPO", "CID"])]
        args: Vec<String>,
    },
    /// Run a generic command on an in-process node (flags pass through)
    Run {
        /// `[<repo-path>] <command> [args...]`; with IPFS_PATH, `<command>` may come first
        #[arg(required = true, num_args = 1.., trailing_var_arg = true, allow_hyphen_values = true)]
        args: Vec<String>,
    },
    /// Nostr notes and direct messages
    Nostr {
        #[command(subcommand)]
        command: NostrCommands,
    },
    /// Launch the ratatui node dashboard (requires `--features tui`)
    Tui(TuiArgs),
}

#[derive(Debug, Args)]
pub struct TuiArgs {
    /// Repo path (falls back to IPFS_PATH)
    pub repo: Option<PathBuf>,
    /// Start the libp2p swarm online
    #[arg(long)]
    pub online: bool,
    /// Use the deterministic offline demo fixture (no node started)
    #[arg(long)]
    pub demo: bool,
    /// Render all tabs + help to SVG/TXT in DIR and exit
    #[arg(long, value_name = "DIR")]
    pub screenshot: Option<PathBuf>,
    /// Initial tab: 1-4 or node, swarm, pubsub, logs (case-insensitive)
    #[arg(long, value_name = "1-4|NAME")]
    pub tab: Option<String>,
}

#[derive(Debug, Subcommand)]
pub enum NostrCommands {
    /// Sign a nostr note, print its JSON, and publish to each `--relay`
    Note {
        /// 64-char hex secret key
        #[arg(long)]
        seckey: String,
        /// Note text
        #[arg(long)]
        content: String,
        /// Event kind
        #[arg(long, default_value_t = 1)]
        kind: i32,
        /// Event tag as k=v (repeatable)
        #[arg(long = "tag", value_name = "K=V")]
        tags: Vec<String>,
        /// Relay websocket URL (repeatable)
        #[arg(long = "relay", value_name = "URL")]
        relays: Vec<String>,
    },
    /// Encrypted direct messages (NIP-04 / kind 44 / NIP-59 gift wrap)
    Dm {
        #[command(subcommand)]
        command: DmCommands,
    },
}

#[derive(Debug, Subcommand)]
pub enum DmCommands {
    /// Encrypt and publish a DM
    Send {
        /// 64-char hex secret key
        #[arg(long)]
        seckey: String,
        /// Recipient 64-char hex pubkey
        #[arg(long)]
        to: String,
        /// Message text
        #[arg(long, required_unless_present = "file", conflicts_with = "file")]
        text: Option<String>,
        /// Read message text from a file
        #[arg(long, conflicts_with = "text")]
        file: Option<PathBuf>,
        /// DM kind: 4 (NIP-04), 44, or 1059 (NIP-59 gift wrap)
        #[arg(long, default_value_t = 44)]
        kind: i64,
        /// Relay websocket URL (repeatable)
        #[arg(long = "relay", value_name = "URL")]
        relays: Vec<String>,
    },
    /// Query relays for DMs addressed to us and decrypt them
    Recv {
        /// 64-char hex secret key
        #[arg(long)]
        seckey: String,
        /// Filter by sender pubkey (checked after gift-wrap unwrap)
        #[arg(long = "with", value_name = "PUBKEY")]
        with_peer: Option<String>,
        /// Maximum events requested per relay
        #[arg(long, default_value_t = 25)]
        limit: i64,
        /// Relay websocket URL (repeatable)
        #[arg(long = "relay", value_name = "URL")]
        relays: Vec<String>,
    },
}

#[cfg(test)]
mod tests {
    use super::*;
    use clap::error::ErrorKind;

    #[test]
    fn add_and_cat_accept_repo_positional_or_single_arg() {
        let one = Cli::try_parse_from(["cipfs", "add", "a.txt"]).unwrap();
        assert!(matches!(
            one.command,
            Commands::Add { args } if args == vec![PathBuf::from("a.txt")]
        ));
        let two = Cli::try_parse_from(["cipfs", "add", "/repo", "a.txt"]).unwrap();
        assert!(matches!(
            two.command,
            Commands::Add { args } if args == vec![PathBuf::from("/repo"), PathBuf::from("a.txt")]
        ));
        let cat = Cli::try_parse_from(["cipfs", "cat", "QmA"]).unwrap();
        assert!(matches!(
            cat.command,
            Commands::Cat { args } if args == vec!["QmA"]
        ));
        let too_many = Cli::try_parse_from(["cipfs", "add", "a", "b", "c"]);
        assert_eq!(too_many.unwrap_err().kind(), ErrorKind::TooManyValues);
    }

    #[test]
    fn run_passes_inner_flags_through_unparsed() {
        let cli = Cli::try_parse_from([
            "cipfs",
            "run",
            "/repo",
            "config",
            "--json",
            "Addresses.Swarm",
            "[\"/ip4/127.0.0.1/tcp/0\"]",
        ])
        .unwrap();
        let Commands::Run { args } = cli.command else {
            panic!("expected run");
        };
        assert_eq!(
            args,
            vec![
                "/repo",
                "config",
                "--json",
                "Addresses.Swarm",
                "[\"/ip4/127.0.0.1/tcp/0\"]"
            ]
        );
    }

    #[test]
    fn nostr_flags_validate_and_reject_typos() {
        let bad_kind = Cli::try_parse_from([
            "cipfs",
            "nostr",
            "note",
            "--seckey",
            "ab",
            "--content",
            "hi",
            "--kind",
            "abc",
        ]);
        assert_eq!(bad_kind.unwrap_err().kind(), ErrorKind::ValueValidation);

        let typo = Cli::try_parse_from([
            "cipfs",
            "nostr",
            "note",
            "--sec keys",
            "ab",
            "--content",
            "hi",
        ]);
        assert!(typo.is_err());

        let dm = Cli::try_parse_from([
            "cipfs",
            "nostr",
            "dm",
            "send",
            "--seckey",
            "ab",
            "--to",
            "cd",
        ]);
        assert_eq!(dm.unwrap_err().kind(), ErrorKind::MissingRequiredArgument);
    }

    #[test]
    fn tui_tab_is_validated_by_tab_from_str() {
        let cli = Cli::try_parse_from(["cipfs", "tui", "--demo", "--tab", "3"]).unwrap();
        let Commands::Tui(t) = cli.command else {
            panic!("expected tui");
        };
        assert!(t.demo);
        assert_eq!(t.tab.as_deref(), Some("3"));
    }
}
