#pragma once

/* Thin CLI verbs backed by the daemon API (offline fallbacks where they
 * make sense) — kubo-alignment pass. */

struct CliArguments;

int ipfs_cli_shutdown(struct CliArguments* args);
int ipfs_cli_stats(struct CliArguments* args);
int ipfs_cli_bootstrap(struct CliArguments* args);
int ipfs_cli_refs(struct CliArguments* args);
int ipfs_cli_block(struct CliArguments* args);
