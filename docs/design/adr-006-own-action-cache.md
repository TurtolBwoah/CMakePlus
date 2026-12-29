# ADR-006: Windhover's own action cache, with a bazel-remote HTTP remote

- **Status:** accepted
- **Date:** 2026-12-12
- **Decision tag:** D4

## Context

D4 asks for a local CAS and action cache keyed as Doc 7 describes, "protocol-compatible
with Bazel REAPI", shipped after the skeleton. Until M5, caching went through sccache or
ccache as a compiler launcher. Those cache compiles only: archives and links, which
dominate the Debug inner loop on Windows (Doc 18 L3), are never cached. They also cannot
check for a new header that shadows a recorded one, which the rebuild oracle tests.

## Decision

- `[cache] backend = "windhover"` turns on Windhover's own cache (`src/cache`, layer 6).
  Under the Ninja executor, every cacheable action runs through the `wind __cache`
  wrapper. Doc 7 allows this as "wrapper (Ninja v1)".
- Compiles use two-level keys. K1 covers the command and the declared inputs. K2 adds
  the discovered headers, each recorded with the search folder that resolved it, so a
  new shadowing header is a miss. Archives and links use one key over their declared
  inputs. Blobs are BLAKE3-addressed and verified on every read.
- The remote speaks the **bazel-remote HTTP protocol**: `GET/PUT /cas/<sha256>` and
  `/ac/<key>`, with the REAPI `ActionResult` protobuf as the AC value. This is not gRPC
  REAPI. Manifests of the two-level keys are stored as ordinary AC entries under a
  derived key. CI writes and developers read (`mode = "auto"`).
- sccache and ccache stay supported as backends.

## Alternatives considered

- **gRPC REAPI.** This needs an HTTP/2 and gRPC stack (grpc++ or a hand-written HTTP/2
  client) in a tool that otherwise has no dependencies. bazel-remote and most REAPI
  servers also serve the HTTP endpoints. gRPC can come later behind the same `Remote`
  interface if a server without HTTP matters.
- **sccache only.** It caches no links or archives and cannot check include shadowing.
- **A new protocol.** D4 rules this out, and so does the existing server ecosystem.

## Consequences

- Clean rebuilds from the cache take seconds. A generated 212-step project went from
  19.3 s to 0.6 s on Linux, with no cost on a cold build. Archive and link hits remove
  most of the Debug relink time.
- One more process spawn per cached action. Gate G1 (ADR-005) measures this overhead.
- Remote entries are SHA-256 addressed and local ones BLAKE3: a pulled blob is hashed
  twice. This is cheap next to the network.
- Revisit when: portable keys are needed across checkouts (spike S6), a team needs a
  gRPC-only server, or G1 moves the wrapper into a native executor.
