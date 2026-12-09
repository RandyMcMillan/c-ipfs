# Security review

## Finding 1: Unauthenticated RPC exposes the node's private key

- **Severity:** High
- **Confidence:** High; source path and a loopback-only live HTTP request verified.
- **Affected code:** `core/daemon.c:27-30,82-100`; `core/api_kubo_rpc.c:320-343,580-608`; `core/http_request.c:2173-2197,2452-2537`; `repo/fsrepo/fs_repo.c:170`
- **Impact:** A client able to reach the RPC listener can request `config/show` without authentication and receive the raw repository config, including the base64-encoded private key. Base64 is reversible encoding, not encryption. Disclosure enables node-identity impersonation and signing. Off-host reachability depends on firewall and network configuration.
- **Source proof:** With `IPFS_RPC_PORT` unset, `core/daemon.c` sets the override to `0`, then starts `http_rpc_thread_wrapper`, which calls `ipfs_start_http_rpc_server`. That legacy function maps port `0` to `DEFAULT_HTTP_RPC_PORT` (`5011`) and calls `rpc_bind_listen("0.0.0.0", ...)`. The accept path calls `ipfs_core_http_request_process` without an authorization check. Its `config/show` route calls `ipfs_core_http_process_config_show`, which opens `<repo>/config` and copies the full file into the response. `repo/fsrepo/fs_repo.c:170` writes the `PrivKey` field into that file.
- **Runtime proof:** A temporary test harness initialized an isolated repo, started the same RPC handler on an ephemeral `127.0.0.1` address with `loopback_only=1`, and sent `GET /api/v0/config/show` with no `Authorization` header. It received HTTP 200 and the response contained the `PrivKey` field; the key value was not printed. The harness was temporary and was removed after the run. Relevant output:

  ```text
  [HTTP RPC] Listening for Kubo API requests on 127.0.0.1:57899
  Unauthenticated loopback config/show returned PrivKey field: PASS
  test_api_kubo_rpc_config_show_proof success!
  All 1 tests passed
  ```

- **Identity-takeover proof:** A second temporary run saved the unauthenticated response, decoded the leaked `PrivKey` (a protobuf header plus a 32-byte Ed25519 seed), derived the Ed25519 public key from that seed with an RFC 8032 implementation, and compared it with the public key embedded in the node's PeerID. The key value was kept `[REDACTED]`. Output:

  ```text
  PeerID (public)                       : 12D3KooWRp62cpRidY9QzDSqPtyvt9Byk8Vi1wcYVX5F5he5SBN3
  pubkey embedded in PeerID             : eda8bdbbcbfa07f2a3aedb6bcf1ea13e72a9770daf084fbeca6521916acfac74
  pubkey derived from LEAKED seed       : eda8bdbbcbfa07f2a3aedb6bcf1ea13e72a9770daf084fbeca6521916acfac74
  leaked key controls this PeerID       : True
  leaked PrivKey value                  : [REDACTED]
  ```

- **Limit of proof:** The live request used the loopback-only instance API, not the daemon's default listener. The default daemon was not started because its source path binds to all IPv4 interfaces. The live test proves the unauthenticated route returns the key field locally; source inspection proves the daemon uses that handler and binds `0.0.0.0`. Off-host reachability still depends on firewall and network configuration.
- **Recommended remediation:** Bind RPC to loopback by default and honor remote bind addresses only under an explicit safe policy. Require authentication for remote access and redact private-key material from configuration responses.

## Scope and limitations

The source review examined daemon/API listeners and routes, gateway request handling and static-file serving, libp2p/Yamux/multistream/Secio parsing, DHT/IPNS and pubsub verification, and repository/filesystem plus CID/CAR/IPLD handling.

No fuzzers or sanitizers were run. One loopback-only live HTTP test was run; no off-host network test was performed.
