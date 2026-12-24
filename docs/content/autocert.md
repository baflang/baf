+++
title = "Automatic HTTPS"
description = "Deploy net/acme/autocert in production: challenges, firewalls, staging, rate limits, and certbot migration."
+++

# Automatic HTTPS with `net/acme/autocert`

This guide covers deploying `net/acme/autocert` in production, configuring
challenges and firewalls, testing safely against Let's Encrypt staging,
handling rate limits, and migrating from certbot.

## Quick start

```baf
import (
	"io"
	"net/acme/autocert"
	"net/http"
)

fn main() error {
	app := http.handler_func((w http.ResponseWriter, r *http.ServerRequest) void => {
		_, _ = io.write_string(w, "hello over HTTPS\n")
	})
	return autocert.serve(app, "example.com", "www.example.com")
}
```

For full control over directory URL, cache location, key type, `dns-01`,
on-demand issuance, logging, and lifecycle events, construct a `Manager` with
`autocert.new_manager(autocert.ManagerConfig{...})`:

- Single-port HTTPS (`tls-alpn-01` by default): call `mgr.listen_and_serve(":443", app)`.
- Custom `http.Server` limits: call `mgr.server(":443", app).listen_and_serve()` (or attach `mgr.tls_config()` to `http.Server.tls_config`).
- Protocol-agnostic TLS listener (HTTP, gRPC, WebSockets, custom protocols): call `mgr.listener(":443")` and pass it to `http.serve` or your own accept loop. Call `mgr.start(scope)` for background ARI and renewal when using `listener()` directly.
- Opting into `http-01` (and HTTP-to-HTTPS redirects): serve `mgr.http_handler(nil)` on port 80, which enables `http-01` automatically unless `enabled_challenges` was set explicitly.

`Manager.tls_config()` leaves `alpn_protocols` empty so `mgr.listener(":443")` stays protocol-agnostic; `http.Server` adds `"h2"` and `"http/1.1"` automatically on its copy, so clients that support HTTP/2 get it, and `net/tls` negotiates `acme-tls/1` whenever `get_certificate` is set. To serve only HTTP/1.1, set `alpn_protocols: []str{"http/1.1"}` on a copy of `mgr.tls_config()` and use that as `http.Server.tls_config`. If you pass `mgr.listener(":443")` directly to `http.serve`, nothing is negotiated and it serves HTTP/1.1.

For static PEM credentials without ACME, construct a `*tls.Config` via `tls.config_from_files(cert, key)` or `tls.config_from_pem(cert_pem, key_pem)` and assign it to `http.Server.tls_config` (or pass it to `http.listen_and_serve_tls`).

## Ports, DNS, and firewall setup

<div class="table-wrap">

| Challenge | Required port / record | Wildcards | Notes |
| --- | --- | --- | --- |
| `tls-alpn-01` | Inbound TCP **443** | No | Enabled and preferred by default. `net/tls` negotiates `acme-tls/1` automatically when `get_certificate` is set. Proxies must pass through TLS without terminating it. |
| `http-01` | Inbound TCP **80** | No | Enabled automatically when `mgr.http_handler(...)` is called (unless `enabled_challenges` is set explicitly). Serves `/.well-known/acme-challenge/<token>` and redirects other GET/HEAD requests to HTTPS (`302`). Must reach the server without blocking `/.well-known/`. |
| `dns-01` | Outbound UDP/TCP **53** + RFC 2136 TSIG update access | Yes | Enabled automatically when `dns.provider` is non-nil (or via `enabled_challenges`). Publishes `_acme-challenge.<domain>` TXT records, polls authoritative nameservers, and deletes only the challenge value on completion. |

</div>

- Default challenge preference is `tls-alpn-01`, then `http-01`, then `dns-01`.
- Set `ManagerConfig.enabled_challenges` to override automatic challenge selection (for example, `http-01`-only behind a TLS-terminating proxy, `dns-01`-only without port 443, or a separate shared `http-01` responder process).
- Wildcard authorizations only permit `dns-01`.
- Point `A` and/or `AAAA` records for every host in `host_policy` to the server.
- For `dns-01`, store the base64 TSIG shared secret in an environment variable or
  secret file (never pass it on command lines or check it into source control).
  Restrict the TSIG key to updating `_acme-challenge.` TXT records for the zone.

## Staging vs. production

- `ManagerConfig.directory_url` defaults to `acme.letsencrypt_directory`
  (production).
- Always test new deployments against `acme.letsencrypt_staging_directory`:
  staging certificates are not browser-trusted, but staging has much higher rate
  limits.
- `Manager` **never** falls back silently to staging or self-signed
  certificates. Setting `fallback_directory_url` also requires explicitly
  setting `fallback_accept_tos: true`.
- To manually verify staging issuance for each challenge type against a domain
  you control, run `tools/acme_staging_check.sh --help`.

## Rate limits and on-demand issuance

- Let's Encrypt enforces strict per-domain and per-account rate limits (failed
  validations, duplicate certificates, and new orders). Always use a persistent
  `DirCache` so restarts reuse existing accounts and certificates instead of
  re-issuing.
- `DirCache` uses `0700` directories, `0600` files, atomic writes, and
  cross-process `flock` locks so multiple processes sharing a cache directory
  coordinate and place only one order per hostname.
- Renewals follow ACME Renewal Information (ARI, RFC 9773) windows first
  (`Retry-After` clamped to 1–24 hours), falling back to 2/3 of certificate
  lifetime (or 1/2 for lifetimes ≤ 10 days) with jitter. Failed attempts back
  off exponentially with jitter while honoring `rateLimited` / `Retry-After`.
- If you do not pass a static `host_policy`, unknown SNI names are rejected
  unless you explicitly supply `OnDemandConfig.decision` (which is also
  protected by sliding-window `per_name_rate_limit` and `global_rate_limit`).

## Storage layout and permissions

`DirCache` stores files under its root directory with mode `0700` for
directories and `0600` for files:

```text
<cache-dir>/
  <ca-scope>/
    accounts/<id>.json      # ECDSA P-256 account key and account URL
    certs/<host>.pem        # Certificate chain (leaf first)
    keys/<host>.key         # PKCS #8 private key (and optional .next.key)
    challenges/<token>      # Ephemeral pending challenge material
  .locks/                   # flock files and stale-lock metadata
```

Use `ManagerConfig.logger` (any `*log.Logger`) and `ManagerConfig.on_event` to
monitor `issued`, `renewed`, `failed`, `ari_early_renewal`, and
`revocation_detected` events. Call `mgr.cert_status(host)` or `mgr.statuses()`
to inspect each certificate's expiry and next scheduled renewal time.

## Migrating from certbot

Import existing PEM certificate chains and PKCS #8 private keys (such as
certbot's `live/<domain>/fullchain.pem` and `privkey.pem`) directly into the
manager and cache:

```baf
status := try mgr.import_files(
	"example.com",
	"/etc/letsencrypt/live/example.com/fullchain.pem",
	"/etc/letsencrypt/live/example.com/privkey.pem",
)
```

`import_files` validates that the key matches the leaf, the hostname matches,
and the certificate has not expired, then stores both files atomically in
`DirCache` and schedules automatic renewal. Use `mgr.export_pem(host)` to export
the cached pair back out in PEM format.
