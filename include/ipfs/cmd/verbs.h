#pragma once

/* Thin CLI verbs backed by the daemon API (offline fallbacks where they
 * make sense) — kubo-alignment pass. */

struct CliArguments;

int ipfs_cli_shutdown(struct CliArguments* args);
int ipfs_cli_stats(struct CliArguments* args);
int ipfs_cli_bootstrap(struct CliArguments* args);
int ipfs_cli_refs(struct CliArguments* args);
int ipfs_cli_block(struct CliArguments* args);

/* c-ipfs sync <dir> — watch-mode auto-sync (#44 phase 1). */
int ipfs_cli_sync(struct CliArguments* args);
int ipfs_cli_commit(struct CliArguments* args);
int ipfs_cli_log(struct CliArguments* args);
int ipfs_cli_checkout(struct CliArguments* args);
