#pragma once

/***
 * ipfswatch: kubo-semantics filesystem watcher — watches paths and adds
 * changed files to the node through the daemon's HTTP API
 * (POST /api/v0/add, multipart), printing one kubo-shaped
 * {"Name","Hash","Size"} line per add.
 *
 * Reached via argv[0] ("ipfswatch"/"c-ipfswatch" hardlink) or directly.
 * Flags: --api <host:port>  (default 127.0.0.1:5011, the kubo-RPC listener)
 *        --interval <ms>    poll interval (default 1000)
 *        --once             single scan: add every file under the paths, exit
 * v1 limit: adds are per-FILE (our HTTP add takes one part); directory-root
 * CIDs need multi-part add support and are future work.
 */
int ipfs_ipfswatch(int argc, char** argv);
