# Security review

## Finding 1: Unauthenticated RPC exposes the node's private key

- **Severity:** High
- **Confidence:** High; source path verified, but no live network request was made.
- **Affected code:** `core/daemon.c:27-30,82-100`; `core/api_kubo_rpc.c:320-343,580-608`; `core/http_request.c:2173-2197,2452-2537`; `repo/fsrepo/fs_repo.c:170`
- **Impact:** A client able to reach the RPC listener can request `config/show` without authentication and receive the raw repository config, including the base64-encoded private key. Base64 is reversible encoding, not encryption. Disclosure enables node-identity impersonation and signing. Off-host reachability depends on firewall and network configuration.
- **Source proof:** With `IPFS_RPC_PORT` unset, `core/daemon.c` sets the override to `0`, then starts `http_rpc_thread_wrapper`, which calls `ipfs_start_http_rpc_server`. That legacy function maps port `0` to `DEFAULT_HTTP_RPC_PORT` (`5011`) and calls `rpc_bind_listen("0.0.0.0", ...)`. The accept path calls `ipfs_core_http_request_process` without an authorization check. Its `config/show` route calls `ipfs_core_http_process_config_show`, which opens `<repo>/config` and copies the full file into the response. `repo/fsrepo/fs_repo.c:170` writes the `PrivKey` field into that file.
- **Runtime evidence:** An isolated temporary repo was initialized with `IPFS_PATH` set to its temp directory; a Python check read only whether `Identity.PrivKey` was present (it did not print the key). The command and output were:

  ```sh
  tmpdir=$(mktemp -d /tmp/c-ipfs-explain.XXXXXX) || exit 1; trap 'rm -rf "$tmpdir"' EXIT; IPFS_PATH="$tmpdir" ./main/ipfs init >/dev/null && python3 -c 'import json,sys; c=json.load(open(sys.argv[1])); print("Initialized repo has Identity.PrivKey:", bool(c.get("Identity", {}).get("PrivKey")))' "$tmpdir/config"
  ```

  ```text
  Initialized repo has Identity.PrivKey: True
  ```

- **Limit of proof:** The default daemon was not started and no live `config/show` RPC was issued, because its default listener binds to all IPv4 interfaces. The runtime check proves the initialized config contains the field; the source trace proves the RPC handler returns that file. Live network reachability was not tested.
- **Recommended remediation:** Bind RPC to loopback by default and honor remote bind addresses only under an explicit safe policy. Require authentication for remote access and redact private-key material from configuration responses.

## Scope and limitations

The source review examined daemon/API listeners and routes, gateway request handling and static-file serving, libp2p/Yamux/multistream/Secio parsing, DHT/IPNS and pubsub verification, and repository/filesystem plus CID/CAR/IPLD handling.

No fuzzers or sanitizers were run. The isolated repo initialization and config-field check above were run; no live integration/network test was performed.
