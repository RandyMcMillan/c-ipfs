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
    long_about = "\
c-ipfs CLI subset in Rust over the in-process libipfs.a engine.

Verbs mirror the C c-ipfs binary for deterministic operations. Use -h for a
short summary or --help (here and on any subcommand) for full details.

EXAMPLES

Initialize a repository and print its peer id:

  cipfs init /tmp/my-repo
  cipfs id /tmp/my-repo

Add and retrieve a file using IPFS_PATH:

  export IPFS_PATH=/tmp/my-repo
  cipfs add ./notes.txt
  cipfs cat <cid>

Run any Kubo-style command in-process (flags pass through untouched):

  cipfs run /tmp/my-repo config --json Addresses.Swarm

Launch the ratatui dashboard (requires --features tui):

  cipfs tui /tmp/my-repo --online --tab swarm
  cipfs tui --demo

ENVIRONMENT

  IPFS_PATH       Default repository path when <repo-path> is omitted.
  DEBUG           Set to 1 or all to enable all libipfs debug scopes.
  DEBUG_<scope>   Enable one lowercase scope, e.g. DEBUG_ping=true,
                  DEBUG_yamux=true, DEBUG_identify=true.

EXIT STATUS

  0   Success.
  1   Runtime or I/O error (missing key, unreadable file, node failure).
  2   Usage error (unknown subcommand/flag, invalid value, missing argument).",
    disable_help_subcommand = true
)]
pub struct Cli {
    #[command(subcommand)]
    pub command: Commands,
}

#[derive(Debug, Subcommand)]
pub enum Commands {
    /// Print the c-ipfs version (hidden alias of --version, kept for C/CI alignment)
    #[command(hide = true)]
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
    /// Add a file and print its CID
    #[command(long_about = "\
Add a file to an offline repo and print its CID on stdout.

With one argument the repository comes from IPFS_PATH; with two arguments
the first is the repository path and the second is the file to add.

EXAMPLES

  cipfs add /tmp/my-repo ./notes.txt
  IPFS_PATH=/tmp/my-repo cipfs add ./notes.txt",
        override_usage = "cipfs add [<REPO>] <FILE>")]
    Add {
        /// `[<repo-path>] <file>`
        #[arg(required = true, num_args = 1..=2, value_names = ["REPO", "FILE"])]
        args: Vec<PathBuf>,
    },
    /// Print the raw bytes of an IPFS object
    #[command(long_about = "\
Write the raw block bytes for <cid> to stdout.

With one argument the repository comes from IPFS_PATH; with two arguments
the first is the repository path and the second is the CID.

EXAMPLES

  cipfs cat /tmp/my-repo QmYwAPJzv5CZsnA625s3Xf2nem2WfP9
  IPFS_PATH=/tmp/my-repo cipfs cat QmYwAPJzv5CZsnA625s3Xf2nem2WfP9",
        override_usage = "cipfs cat [<REPO>] <CID>")]
    Cat {
        /// `[<repo-path>] <cid>`
        #[arg(required = true, num_args = 1..=2, value_names = ["REPO", "CID"])]
        args: Vec<String>,
    },
    /// Run a generic command on an in-process node (flags pass through)
    #[command(long_about = "\
Start an offline in-process node and dispatch a Kubo-style command string.

Everything after <command> (including --flags) is passed through verbatim.
When IPFS_PATH is set and the first argument is not an existing directory,
the first argument is treated as <command> and IPFS_PATH is the repo.

EXAMPLES

  cipfs run /tmp/my-repo version
  cipfs run /tmp/my-repo config --json Addresses.Swarm
  IPFS_PATH=/tmp/my-repo cipfs run id",
        override_usage = "cipfs run [<REPO>] <COMMAND> [ARGS]...")]
    Run {
        /// `[<repo-path>] <command> [args...]`; with IPFS_PATH, `<command>` may come first
        #[arg(required = true, num_args = 1.., trailing_var_arg = true, allow_hyphen_values = true, value_names = ["REPO_OR_COMMAND", "ARGS"])]
        args: Vec<String>,
    },
    /// Nostr notes and direct messages
    #[command(long_about = "\
Sign, verify, publish, and query nostr events through libipfs.a.

Subcommands: 'note' signs and optionally publishes a kind-N note;
'dm send' / 'dm recv' handle encrypted DMs (NIP-04 kind 4, kind 44,
and NIP-59 kind 1059 gift wrap).")]
    Nostr {
        #[command(subcommand)]
        command: NostrCommands,
    },
    /// Launch the ratatui node dashboard (requires `--features tui`)
    #[command(long_about = "\
Launch the ratatui node dashboard (built with --features tui).

Tabs: Node (identity + wire counters), Swarm (peers), Pubsub (topics +
messages), Logs (level/source filters + follow). Press ? in the TUI for
keybindings; q or Ctrl+C quits and restores the terminal.

EXAMPLES

  cipfs tui /tmp/my-repo --online
  cipfs tui /tmp/my-repo --online --tab logs
  cipfs tui --demo --tab pubsub
  cipfs tui --screenshot docs/screenshots")]
    Tui(TuiArgs),
}

#[derive(Debug, Args)]
#[command(long_about = "\
Launch the ratatui node dashboard (built with --features tui).

Tabs: Node (identity + wire counters), Swarm (peers), Pubsub (topics +
messages), Logs (level/source filters + follow). Press ? in the TUI for
keybindings; q or Ctrl+C quits and restores the terminal.

EXAMPLES

  cipfs tui /tmp/my-repo --online
  cipfs tui /tmp/my-repo --online --tab logs
  cipfs tui --demo --tab pubsub
  cipfs tui --screenshot docs/screenshots")]
pub struct TuiArgs {
    /// Repo path (falls back to IPFS_PATH)
    pub repo: Option<PathBuf>,
    /// Start the libp2p swarm online
    #[arg(long)]
    pub online: bool,
    /// Use the deterministic offline demo fixture (no node started)
    #[arg(long, long_help = "Run the TUI against a built-in deterministic fixture instead of starting a node. Useful for UI development and screenshots.")]
    pub demo: bool,
    /// Render all tabs + help to SVG/TXT in DIR and exit
    #[arg(long, value_name = "DIR", long_help = "Headlessly render Node, Swarm, Pubsub, Logs, and the help overlay via TestBackend into DIR as tui-<view>.svg and tui-<view>.txt, then exit without entering raw mode.")]
    pub screenshot: Option<PathBuf>,
    /// Initial tab: 1-4 or node, swarm, pubsub, logs (case-insensitive)
    #[arg(long, value_name = "1-4|NAME", long_help = "Select the initial tab: 1 (node), 2 (swarm), 3 (pubsub), 4 (logs), or the case-insensitive tab name. Invalid values exit with code 2.")]
    pub tab: Option<String>,
}

#[derive(Debug, Subcommand)]
pub enum NostrCommands {
    /// Sign a nostr note, print its JSON, and publish to each `--relay`
    #[command(long_about = "\
Sign a nostr event with --seckey (tags included in the event id), print the
signed JSON to stdout, then publish it to every --relay given.

Publishing to each relay is attempted even if an earlier relay fails;
the exit code is 1 if any relay rejected or could not be reached.

EXAMPLES

  cipfs nostr note --seckey <hex> --content 'hello world'
  cipfs nostr note --seckey <hex> --content 'hello' --tag t=cipfs --relay wss://nos.lol")]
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
    use clap::{error::ErrorKind, CommandFactory};

    #[test]
    fn short_help_is_brief_long_help_verbose_and_redundant_subcommands_hidden() {
        let mut cmd = Cli::command();
        let short = cmd.render_help().to_string();
        let long = cmd.render_long_help().to_string();

        assert!(short.contains("Usage: cipfs <COMMAND>"));
        assert!(!short.contains("EXAMPLES"), "short -h stays brief");
        assert!(long.contains("EXAMPLES"));
        assert!(long.contains("IPFS_PATH"));
        assert!(long.contains("DEBUG_<scope>"));
        assert!(long.contains("EXIT STATUS"));
        assert!(long.len() > short.len() * 2, "verbose --help");

        for help in [&short, &long] {
            assert!(!help.contains("  help  "), "help subcommand hidden: {help}");
            assert!(
                !help.contains("  version  "),
                "version subcommand hidden in favor of --version: {help}"
            );
            assert!(help.contains("--version"), "--version flag listed");
        }

        assert!(matches!(
            Cli::try_parse_from(["cipfs", "version"]),
            Ok(Cli {
                command: Commands::Version
            })
        ));
        assert_eq!(
            Cli::try_parse_from(["cipfs", "help"]).unwrap_err().kind(),
            ErrorKind::InvalidSubcommand
        );
    }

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
