# Security review

## Finding 1: Unauthenticated RPC exposes the node's private key

- **Severity:** High
- **Confidence:** 10/10
- **Affected code:** `core/api_kubo_rpc.c:607`; `core/http_request.c:2173-2197,2536-2537`; `core/daemon.c:89-99`
- **Impact:** A remote party able to reach the RPC listener can call `config/show` without authentication and retrieve raw repository configuration, including the base64-encoded private key. This permits node-identity impersonation and signing.
- **Evidence:** The daemon starts the RPC listener by default; the listener binds to `0.0.0.0`; request dispatch has no authentication check; and the `config/show` handler returns raw repository configuration.
- **Recommended remediation:** Bind RPC to loopback by default and honor remote bind addresses only under an explicit safe policy. Require authentication for remote access and redact private-key material from configuration responses.

## Scope and limitations

The read-only source review examined daemon/API listeners and routes, gateway request handling and static-file serving, libp2p/Yamux/multistream/Secio parsing, DHT/IPNS and pubsub verification, and repository/filesystem plus CID/CAR/IPLD handling.

No tests, fuzzers, sanitizers, or live integration checks were run.
