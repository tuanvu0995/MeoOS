# HTTPS: design, library choice and measurements

How to use HTTPS is in [https.md](https.md). This file records why it is built the way it is.

## Requirements

Outgoing HTTPS for Rust programs and the shell's `wget`; TLS 1.3 and 1.2; verification against an updatable
root CA set, host name check, validity dates against a believable clock, SNI; no "skip verification"; an
established TLS library (no own cryptography); light, compact, stable and fast before more features.

## Architecture

```
program ── c3https::Client ── TlsStream<S: Stream> ── rustls (unbuffered API)
                                      │                  │
                  Stream = meokit::net::TcpStream        ├─ ring ── getrandom ── getrandom system call
                                      │                  ├─ rustls-webpki ── CA bundle (ca.rs, /etc/ssl)
                               socket system calls       └─ clock (the shared page)
```

* **A library in the program, not a service.** `rust/c3https` is linked into each program that uses it, so
  the data from the network is parsed with that program's rights, never in the kernel, and the network
  permission applies without any code of its own. The cost is a copy of TLS and the CA bundle in each such
  program (today `wget`); programs that must stay small can share one by being one program under several
  names (the `aliases` table in `proc/exec.c`, as the archive commands do).
* **A crate of its own**, so that only programs that use HTTPS compile and link TLS.
* **Programs that use it are built hard-float** (`USER_HF_RUST_TARGET` in `arch.mk`, `CRATE_APPS` in
  `user/user.mk`): `ring` needs NEON on ARM64 and SSE2 on amd64. `wget` is therefore the crate `rust/wget`.
  See [The amd64 target](#the-amd64-target).
* `TlsStream` drives rustls' *unbuffered* connection API (the one available without `std`) over a
  three-method `Stream` trait, so it does not care what the transport is.
* **Randomness.** The cryptography crates get random bytes only through `getrandom`, and on both architectures
  it ends in one function of `entropy.rs`, which asks the kernel without waiting. There is no fallback: while
  the generator is not seeded the call fails and `TlsStream::connect` returns `NoEntropy`. On ARM64 that
  function is `getrandom`'s custom backend. On a `linux` target `getrandom` has a fixed backend that calls
  `syscall(SYS_getrandom)`, so `entropy.rs` defines `syscall` (that one call, everything else is refused) and
  `__errno_location`, and the crate is built with `linux_disable_fallback`, which removes the
  `/dev/urandom` path. `tools/https-test.py` checks that two runs send different random bytes.
* **Clock.** 0 (not set), or any time before the date of the built-in CA bundle, is "no time", which fails
  the handshake with `ClockNotSet`. The floor exists because SNTP is not authenticated: without it an
  attacker on the path could move the clock back and make an expired (possibly compromised) certificate
  valid again. On a machine with a hardware clock ([time.md](../system/time.md)) the system clock is set at boot, so
  HTTPS does not wait for NTP.
* **Root CAs.** See [https.md](https.md#root-certificates). The built-in bundle is used in place from the
  program's read-only data; a bundle from the data partition is copied to the heap.
* **`wget`** is a program (`rust/wget`).

## The amd64 target

Stable Rust has no bare-metal x86-64 target with the vector registers: `x86_64-unknown-none` is soft-float, and
turning that off with target features changes the ABI under the precompiled `core`. So the programs of
`CRATE_APPS` are compiled for `x86_64-unknown-linux-musl`, whose `core` and `alloc` rustup ships ready made.
Only the compiler target is used, none of its system:

* The programs are `no_std` and `no_main`, linked at `sdk/user/app.ld`, start at our `crt0.S` and use `libc3.a`.
* The linker is `rust-lld` with `link-self-contained=no`, so no musl start file or library is taken. The
  `libc` crate asks for `-lc`; an empty archive answers. A symbol that nothing of ours defines fails the link.
* `sdk/user/arch/x86_64/rust_support.c` holds the two functions the precompiled libraries expect (`bcmp`,
  `_Unwind_Resume`), and `rust/c3https` the two that `getrandom` calls (above).
* The C and assembly of `ring` are built by `x86_64-elf-gcc`, freestanding, with the headers in `include/libc`.
* The programs have no thread-local storage and no relocations to apply when they start.

A custom target file would need a nightly compiler and `build-std`; that is the way to take if a `linux` cfg
in some crate ever gets in the way. The kernel is not affected: it stays without SSE.

## Library choice

TLS is **rustls** 0.23 (decided on 2026-12-24): memory safe, maintained, the library Servo uses, with the
cryptography underneath pluggable through its `CryptoProvider`. mbedTLS was the alternative: about a third of
the size, but C that parses data from the network. BearSSL (no TLS 1.3) and embedded-tls (no TLS 1.2,
incomplete certificate verification) do not meet the requirements.

### The cryptography provider

rustls' **ring** provider, with ring 0.17.14 vendored in `third_party/ring` (2026-12-25). It replaced
`rustls-rustcrypto`, an experimental provider that was a release blocker.

The alternatives, checked against the published sources: **aws-lc-rs**, rustls' default, needs `std`
([rustls issue 3373](https://github.com/rustls/rustls/issues/3373)) and libc headers `user/` does not have;
mbedTLS is C that parses data from the network.

**No post-quantum key exchange**: ring has none (no X25519MLKEM768), and rustls 0.23.48 deprecated its ring
provider for that reason, so it may go away in a later rustls. The provider it replaced had none either.
**Open:** what to move to when that matters.

What ring needs from MeoOS:

* **A build patch** (ARM64 only). ring ships ARM64 assembly but builds it only for operating systems it knows, while its
  Rust code calls it on every ARM64 target ([issue 1793](https://github.com/briansmith/ring/issues/1793)).
  `third_party/ring/vendor.py` adds `target_os = "none"` to that list and documents how to update. No
  cryptography is changed.
* **NEON.** ring refuses to compile for ARM64 without it, so the programs are hard-float. This is safe: the
  kernel does not use the FP/SIMD registers, saves and restores them for every thread on a task switch
  (`arch/arm64/trap.c`, `switch_user_state`) and keeps them across signal handlers (`arch/arm64/signal.c`).
  `libc3.a` is soft-float, and no function of it takes or returns a floating-point number.
* **amd64.** ring picks its AES, carry-less multiplication, AVX and AVX2 code by CPUID. The kernel enables
  what it saves: it sets XCR0 to x87, SSE and, where the CPU has it, AVX, and saves that state of every thread
  with XSAVE (FXSAVE without it). AVX-512 stays off, so no code may use it, and CPUID users see that in XCR0.
* **No CPU detection** on ARM64, so the ARMv8 AES, PMULL and SHA instructions are not used even where the
  CPU has them: AES-GCM and SHA run as NEON or plain code. **Planned**: read the CPU features from the system.
* **Alignment.** The C parts are compiled with `-mstrict-align`, like the Rust code of the target
  (`arch/arm64/arch.mk`, `USER_HF_CFLAGS`).

Only `rust/c3https/src/tls.rs` names the provider. Nothing above it depends on the choice. `rustls-webpki`
(0.103.17) in the lock file is newer than the fixes of the advisories that concern a client. Client
certificates are refused, so no long-term private key is ever loaded.

## Programs with their own TLS

Programs built for other systems (Linux binaries such as `uv` or `fnm`, which MeoOS does not run yet) do not
use `c3https` or its bundle. From their sources on 2026-12-25 (nothing was run): `uv` uses built-in Mozilla
roots unless `SSL_CERT_FILE` or the system store is asked for; `fnm` uses built-in roots and adds the
system's if there are any. Neither needs a PEM file for downloads from public servers.

GnuTLS as Debian builds it reads `/etc/ssl/certs/ca-certificates.crt` only; the system writes that file at boot
([https.md](https.md#the-pem-file)). The Python that `uv` downloads looks for `/etc/ssl/cert.pem`, which is not
there (**Planned**).

## Open questions

* **CA bundle updates on a running system** are a root-owned, unsigned file. Bundles could be signed with the
  package signing key.
* **Revocation**: none today. rustls-webpki supports CRLs; OCSP is not supported.

## Measurements

### Image size

ARM64, measured on 2026-12-25: the same machine and toolchain built this change and the commit it is based on.

| What | Added |
|---|---|
| `text` of the whole image (`c3os.elf`) | 653,088 bytes (8,496,352 to 9,149,440, about 7.7 %); `data` and `bss` unchanged |
| of which `wget.elf`, stripped (TLS, cryptography, HTTP client, CA bundle) | 643,512 bytes |
| of which the CA bundle | 51,236 bytes |

Every further program that uses HTTPS adds a similar copy (see "A library in the program" above).

The PEM file for other programs ([https.md](https.md#the-pem-file)) adds 168,476 bytes of read-only data to the
kernel image (113 certificates, source data of 2026-12-03) and takes the same space again on the data partition.

### Memory and speed

Measured on 2026-12-24 on an earlier build, where the client was linked into the kernel image, QEMU 11.2
`virt`, software emulation on an Apple Silicon computer. **Not measured again** for the program form; treat
them as an order of magnitude.

* A client-only mbedTLS 3.6.8 configuration measured 158 KB at `-Os` (size only, never run).
* One open TLS session held 11 to 27 KB of heap after the handshake; peak stack during the handshake 37 to
  45 KB (a program's stack is 1 MB).
* TLS handshake with well-known servers: 44 to 85 ms for TLS 1.3, after a 37 to 69 ms TCP connect.
