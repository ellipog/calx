---
title: std.net.tls
description: "A client's side of TLS for any protocol: a connection to a host and port with the system's TLS and its certificate checks, whose bytes are the program's own."
---

# `std.net.tls`

A client's side of TLS for any protocol, as Python's `ssl.create_default_context().wrap_socket(sock, server_hostname=host)` gives one: mail, a database, or a protocol of the program's own. For HTTPS and `wss://` there's [`std.http`](http.md) and [`std.http.websocket`](http-websocket.md), and for the server's side [`std.net`'s TLS](net.md#tls).

The system's own TLS makes the connection, so certificates are checked as `std.http`'s are: before anything the program sends goes out, the server's must chain to a root the system trusts, be for the host it was asked for, and be in date. Nothing turns that off. A server whose certificate comes from an authority of its own is reached with [`trust`](#a-certificate-of-ones-own).

```
import std.net.tls.{connect}

fn main() ! Error {
    let conn = try connect("imap.example.com", 993)
    let greeting = try conn.receive(5000)
    println(String.from_utf8(greeting ?? []) ?? "?")    // * OK IMAP4rev1 ready
    try conn.send("a1 LOGOUT\r\n".to_bytes())
    conn.close()
}
```

Each connection runs on a thread of its own, which sends what the program queued and keeps what comes until the program takes it. It uses no [`std.net`](net.md#threads) `Net`, so a program with one can have both.

What fails says why, and the host needn't be reachable to see that:

```calx
import std.net.tls.{Error, connect}

fn main() {
    match connect("not a host", 443) {
        ok(conn) => conn.close(),
        err(e) => println("{e} {e == Error.BadHost}"),    // out: not a host and port true
    }
}
```

## Items

| Item | Gives |
| --- | --- |
| `connect(host: String, port: u16, timeout_ms: u32 = 30000, trust: List<String> = []) -> TlsConn ! Error` | A connection to `host`, a name or an IP address, once it's open. Opening, TCP and the handshake both, may take `timeout_ms` |
| `open(host: String, port: u16, timeout_ms: u32 = 30000, trust: List<String> = []) -> TlsConn` | The same, at once, while it opens on its own thread, for a program with a loop of its own |
| `conn.is_open() -> bool` | Whether the handshake is done and it hasn't closed |
| `conn.wait_open() ! Error` | Waits while it opens, and fails with why if it didn't |
| `conn.agreed() -> Agreed?` | What the handshake agreed, or `none` while it opens |
| `conn.send(bytes: List<u8>) ! Error` | Sends bytes, or queues them while the connection opens. It doesn't wait |
| `conn.unsent() -> usize` | How many of the bytes sent the connection hasn't taken yet |
| `conn.receive(timeout_ms: u32) -> List<u8>? ! Error` | The next bytes from the server, waiting up to `timeout_ms` for some, or `none`. With 0 it doesn't wait |
| `conn.waker() -> Waker` | Wakes `receive` from another thread. It's `Copy` and `Send` |
| `conn.wake_on(waker: std.net.Waker)` | Wakes a `Net`'s poll each time bytes come, and as the connection opens or ends |
| `conn.close()` | Closes it once what was sent has gone, waiting for that for the timeout it was opened with, up to 10 seconds |
| `Agreed` | `certificates`, `version` and `cipher`: see [below](#what-was-agreed) |
| `Error` | Why it didn't open, or what it ended with: see [below](#errors) |

TLS is a stream of bytes, so how they're cut up says nothing: what the server sent at once can come in several parts, or together with what it sent before.

`send` never waits for the server, so a program that sends more than it wants kept in memory looks at `unsent` and goes on once most has gone. In the other direction about 1 MiB is read ahead of the program. A server that sends more waits until the program takes some, as it would for a program that doesn't read its socket.

## A certificate of one's own

With `trust`, PEM texts of one or more certificates each, the connection trusts those in place of the system's roots, as [`std.http`'s `trust`](http.md) does and Python's `create_default_context(cafile=...)`:

```
let root = read_text("our-authority.pem")!!
let conn = try connect("db.internal", 5433, trust: [root])
```

The host's name and the dates are checked as ever. `trust` panics on a text that has no certificate in it, or one that isn't base64.

## In a loop

A program with a loop of its own calls `open`. What it sends meanwhile goes once the connection is open, and `receive(0)` takes what has come, without waiting. Given a `Net`'s [`Waker`](net.md), the connection wakes the poll as something comes, rather than the loop looking every few milliseconds:

```
let conn = open("example.com", 6697)
conn.wake_on(net.waker()!)
loop {
    var events = List<Event>()
    net.poll(1000, mut events)
    // ... the events of the Net's own connections
    while let bytes = try conn.receive(0) {
        handle(bytes)
    }
}
```

Wakes that come before a poll are one, so after one the loop takes all that's there.

## What was agreed

| Field of `Agreed` | What it is |
| --- | --- |
| `certificates: List<List<u8>>` | The certificates the server sent, in DER: its own first, then each that signed the one before it. [`std.crypto`'s `X509Certificate`](crypto.md#x509-certificates) reads one, as for pinning a key |
| `version: u16` | TLS's number for its version: `0x0304` is TLS 1.3 and `0x0303` is TLS 1.2 |
| `cipher: u16` | TLS's number for the cipher suite, as [IANA lists them](https://www.iana.org/assignments/tls-parameters/tls-parameters.xhtml): `0x1301` is TLS_AES_128_GCM_SHA256 |

On Linux and macOS, `version` and `cipher` are 0 where libcurl's TLS library isn't OpenSSL, LibreSSL or BoringSSL, such as Debian's GnuTLS build of it: the connection is checked all the same.

The handshake offers no application protocol (ALPN), so a server that insists on one refuses it, and it gives no certificate of the client's.

## Errors

| `Error` | When |
| --- | --- |
| `BadHost` | The host is empty or has something in it other than ASCII letters, digits, `.`, `-`, `_` and an IPv6 address's `:`, or the port is 0 |
| `Resolve` | No name server knows the host |
| `Connect` | Nothing answered at the host and port |
| `Tls` | The handshake failed: the server doesn't speak TLS, or its certificate isn't trusted, is for another host or is out of date |
| `Timeout` | It didn't open in time |
| `Closed` | The server ended the connection, or it broke, once it was open |
| `Unavailable` | On Linux, libcurl isn't installed, or with `trust` it can't take certificates from memory, as one older than 7.77 can't |
| `Os(code)` | Something else, with the system's error code |

What came before the end is given first, and then `receive` fails with how it ended, and so does each call after.

## How it's built

[std/net/tls.calx](../../std/net/tls.calx) is the API. The connection is the one a [WebSocket](http-websocket.md#how-its-built) has, in [runtime/calx_http.c](../../runtime/calx_http.c), without the WebSocket's handshake and frames:

| Platform | The connection |
| --- | --- |
| Windows | Winsock, with Schannel: TLS 1.3 from Windows 10 1809 and 11, and 1.2 before. With `trust`, crypt32 builds the server's chain with an engine that has only those roots, and checks it for the host |
| Linux, macOS | libcurl, in its connect-only mode, told to offer no ALPN protocol |
| iOS | Network.framework, and with `trust`, SecTrust with only those certificates as its anchors |

[tests/std/net_tls_client.calx](../../tests/std/net_tls_client.calx) checks it against servers of `std.net`'s on loopback, each with a certificate an authority made in the test signed: refused without `trust`, by another authority, for another name and out of date, then 48 MiB one way and 20 MiB the other, and each way a connection ends.
