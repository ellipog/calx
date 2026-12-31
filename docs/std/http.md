---
title: std.http
description: HTTP and HTTPS requests with any method, on the system's own client, WinHTTP on Windows, URLSession on iOS and libcurl on Linux and macOS, off the program's thread so its loop goes on while it waits, in HTTP/1.1 or HTTP/2, over connections kept for the requests after them.
---

# `std.http`

Requests with [any method](#any-method), GET, POST, PUT, PATCH, DELETE, HEAD or another, over HTTP and HTTPS, in HTTP/1.1 or [HTTP/2](#http2). An online-mode server uses it to ask Mojang's session server whether a player who's logging in has joined.

Requests go through the system's own client, so the system checks certificates against the roots it trusts, as browsers do: WinHTTP on Windows, URLSession on iOS, and libcurl on Linux and macOS. To answer requests rather than make them, there's [std.http.server](http-server.md), to talk to a WebSocket, [std.http.websocket](http-websocket.md), and to read server-sent events, [std.http.sse](http-sse.md), over the [streams](#reading-a-response-as-it-comes) below.

A script that only wants what's at a URL calls `fetch`, which waits for the answer:

```
import std.http.{fetch}
import std.json.{parse}

fn main() ! Error {
    let resp = try fetch("https://piston-meta.mojang.com/mc/game/version_manifest_v2.json")
    let manifest = try parse(String.from_utf8(resp.body) ?? String())
    println("{resp.status} {manifest.pointer("/latest/release")}")    // 200 some("26.3")
}
```

Each request runs off the program's thread. `get`, `post` and the others return at once, `done` says when the request has finished, and `wait` takes the response. A server's loop asks `done` each tick and goes on with its work until then, as a game server's login might wait on an authentication service.

```calx
import std.env.{args}
import std.http.{Header, get}

fn main() {
    let a = args()
    if a.is_empty() {
        println("give a URL, such as https://api.minecraftservices.com/publickeys")    // out: give a URL, such as https://api.minecraftservices.com/publickeys
        return
    }
    let accept = Header { name: "Accept", value: "application/json" }
    var r = get(a[0].copy(), [accept], 5000, 1048576)
    while not r.done() {
        // A server would go on with its tick here.
    }
    match r.wait() {
        ok(resp) => println("{resp.status}, {resp.body.len()} bytes, {resp.header("content-type") ?? "no type"}"),
        err(e) => println("no response: {e}"),
    }
}
```

| Item | Gives |
| --- | --- |
| `get(url: String, headers: List<Header>, timeout_ms: u32, limit: usize, version: Version = Version.Http1, redirects: u32 = 10, connect_timeout_ms: u32 = 0, read_timeout_ms: u32 = 0, public_only: bool = false, trust: List<String> = []) -> Request` | Starts a GET. The whole request may take `timeout_ms` milliseconds, and the body may be at most `limit` bytes. `connect_timeout_ms` and `read_timeout_ms` limit the connection and each wait for something to come within that ([timeouts](#timeouts)). `version` is the HTTP it asks for ([HTTP/2](#http2)). `redirects` is the most redirects it follows, and with 0 the response is the redirect itself ([what's sent](#whats-sent)). With `public_only` it connects only to public addresses ([public addresses only](#public-addresses-only)), and with `trust` it trusts the certificates given in place of the system's roots ([trusting given certificates](#trusting-given-certificates)) |
| `get_to_file(url: String, headers: List<Header>, path: String, timeout_ms: u32, resume: bool = false, version: Version = Version.Http1, redirects: u32 = 10, connect_timeout_ms: u32 = 0, read_timeout_ms: u32 = 0, public_only: bool = false, trust: List<String> = []) -> Request` | Starts a GET whose body is written to the file at `path` as it comes, and with `resume` from where the file ends ([downloading to a file](#downloading-to-a-file)) |
| `post(url: String, headers: List<Header>, body: List<u8>, timeout_ms: u32, limit: usize, version: Version = Version.Http1, redirects: u32 = 10, connect_timeout_ms: u32 = 0, read_timeout_ms: u32 = 0, public_only: bool = false, trust: List<String> = []) -> Request` | Starts a POST of `body`. Give a `Content-Type` header for it |
| `post_file(url: String, headers: List<Header>, path: String, timeout_ms: u32, limit: usize, version: Version = Version.Http1, redirects: u32 = 10, connect_timeout_ms: u32 = 0, read_timeout_ms: u32 = 0, public_only: bool = false, trust: List<String> = []) -> Request` | Starts a POST whose body is the file at `path`, read as it's sent ([uploading a file](#uploading-a-file)) |
| `put(url: String, headers: List<Header>, body: List<u8>, timeout_ms: u32, limit: usize, version: Version = Version.Http1, redirects: u32 = 10, connect_timeout_ms: u32 = 0, read_timeout_ms: u32 = 0, public_only: bool = false, trust: List<String> = []) -> Request` | Starts a PUT of `body` |
| `put_file(url: String, headers: List<Header>, path: String, timeout_ms: u32, limit: usize, version: Version = Version.Http1, redirects: u32 = 10, connect_timeout_ms: u32 = 0, read_timeout_ms: u32 = 0, public_only: bool = false, trust: List<String> = []) -> Request` | Starts a PUT whose body is the file at `path`, as `post_file` does |
| `patch(url: String, headers: List<Header>, body: List<u8>, timeout_ms: u32, limit: usize, version: Version = Version.Http1, redirects: u32 = 10, connect_timeout_ms: u32 = 0, read_timeout_ms: u32 = 0, public_only: bool = false, trust: List<String> = []) -> Request` | Starts a PATCH of `body` |
| `delete(url: String, headers: List<Header>, timeout_ms: u32, limit: usize, version: Version = Version.Http1, redirects: u32 = 10, connect_timeout_ms: u32 = 0, read_timeout_ms: u32 = 0, public_only: bool = false, trust: List<String> = []) -> Request` | Starts a DELETE, with an empty body |
| `head(url: String, headers: List<Header>, timeout_ms: u32, version: Version = Version.Http1, redirects: u32 = 10, connect_timeout_ms: u32 = 0, read_timeout_ms: u32 = 0, public_only: bool = false, trust: List<String> = []) -> Request` | Starts a HEAD: the status and headers a GET would give, and no body |
| `request(method: String, url: String, headers: List<Header>, body: List<u8>, timeout_ms: u32, limit: usize, version: Version = Version.Http1, redirects: u32 = 10, connect_timeout_ms: u32 = 0, read_timeout_ms: u32 = 0, public_only: bool = false, trust: List<String> = []) -> Request` | Starts a request with any method ([below](#any-method)) |
| `fetch(url: String, timeout_ms: u32 = 60000, version: Version = Version.Http1, redirects: u32 = 10, connect_timeout_ms: u32 = 0, read_timeout_ms: u32 = 0, public_only: bool = false, trust: List<String> = []) -> Response ! Error` | GETs `url` and waits for the answer, for scripts, as Python's `requests.get(url)`: no headers of its own and a body of up to 1 GiB. Any status is an answer, a redirect with `redirects: 0` too; only no answer is an error |
| `r.done() -> bool` | Whether the request has finished, so `wait` won't wait |
| `r.wake_on(waker: Waker)` | Wakes the [`std.net.Waker`](net.md)'s `Net`, such as a server's, as the request finishes, or at once if it has ([below](#waking-a-servers-loop)) |
| `r.progress() -> Progress` | How much of the body has come so far, while the request runs or once it's done, for a progress bar. Nothing has come until the headers have, and once the response is taken it's 0 of an unknown length |
| `Progress { received: u64, total: u64? }` | The bytes of the body that have come, and its length in all if the server gave a `Content-Length` |
| `r.wait() -> Response ! Error` | Waits for it to finish and takes the response. Panics if it was taken already, by `r` or a copy of it |
| `Header { name: String, value: String }` | A header line |
| `resp.status: u32` | The status code: 200, or 204 when the session server says a player hasn't joined |
| `resp.reason: String` | The status line's reason phrase, such as `Not Found`, as an HTTP/1.x server sent it, as Java's `getResponseMessage` and httpx's `reason_phrase`. Empty for HTTP/2, which has none, and on iOS |
| `resp.headers: List<Header>` | The response's header lines, in the order they came, with each value trimmed. HTTP/2 sends names in lower case, and on Linux and macOS they come so; WinHTTP and URLSession give them in their own case |
| `resp.body: List<u8>` | The body |
| `resp.header(name: String) -> String?` | The first header named `name`, ignoring case, as HTTP compares names |
| `resp.version: String` | The HTTP the response came in, `HTTP/1.1`, `HTTP/2` or `HTTP/1.0`, as httpx's `r.http_version`, and on iOS `HTTP/3` too |
| `resp.reused: bool` | Whether it came over a connection that was open already ([connections](#connections)) |
| `resp.timings: Timings` | How long its steps took ([timings](#timings)) |

A download shows how far it has come by asking `progress` while it waits, as `calx update` draws its progress bar:

```calx
import std.env.{args}
import std.http.{get}
import std.thread.{sleep}

fn main() {
    let a = args()
    if a.is_empty() {
        println("give a URL to download")    // out: give a URL to download
        return
    }
    var r = get(a[0].copy(), [], 600000, 1 << 30)    // 1 GiB at most
    while not r.done() {
        let p = r.progress()
        match p.total {
            some(total) => print("\r{p.received * 100 / (total + 1)}%"),
            none => print("\r{p.received} bytes"),
        }
        unsafe { sleep(100_000_000) }    // a tenth of a second
    }
    match r.wait() {
        ok(resp) => println("\r{resp.body.len()} bytes"),
        err(e) => println("\rno response: {e}"),
    }
}
```

They panic if the timeout is 0, or if a header is one that `std.http` writes itself (`Host`, `Content-Length`, `Transfer-Encoding` or `Connection`). They also panic if a header's name has a byte HTTP doesn't allow in names, or its value has a line break or a zero byte. Those would let a value a player chose start a header of its own. `request` checks its method the same way.

## Any method

`request` starts a request with any method, as Python's `requests.request(method, url, headers=h, data=body)` does: a REST API's PUT, PATCH and DELETE, `OPTIONS`, or WebDAV's `PROPFIND`. `put`, `patch`, `delete` and `head` are short for the usual ones.

```calx
import std.env.{args}
import std.http.{Header, request}

fn main() {
    let a = args()
    if a.is_empty() {
        println("give a URL to PATCH, such as https://httpbin.org/patch")    // out: give a URL to PATCH, such as https://httpbin.org/patch
        return
    }
    let json = Header { name: "Content-Type", value: "application/json" }
    var r = request("PATCH", a[0].copy(), [json], #"{"name": "calx"}"#.to_bytes(), 60000, 1 << 20)
    match r.wait() {
        ok(resp) => println("{resp.status}, {resp.body.len()} bytes"),
        err(e) => println("no response: {e}"),
    }
}
```

- The method is sent as it's written, since HTTP's methods are case-sensitive: `PATCH`, not `patch`. It panics if the method has a byte HTTP doesn't allow in one, such as a space, or is `CONNECT`, whose target is a host and port.
- Every method but GET and HEAD sends its body with its `Content-Length`, 0 when it's empty, as Python's requests sends it. URLSession always does, so the other systems do too. `delete` sends an empty body, and `request("DELETE", ...)` sends one with something in it.
- A GET or HEAD with a body panics: URLSession won't send one.
- A HEAD's response has no body, whatever its `Content-Length` says, so `head` takes no limit, and `progress` gives no total.
- [Redirects](#whats-sent) keep the method and body, except that a 303 makes the request a GET, and so does a 301 or 302 after a POST.

## Downloading to a file

`get` holds the whole body in memory. `get_to_file` writes it to a file as it comes, so a file bigger than memory can be fetched, as Python's `urllib.request.urlretrieve(url, path)` and Go's `io.Copy(file, resp.Body)` do. `progress` counts what has been written. With `resume: true`, a file that's there already is taken as the start of the body, and the rest is asked for with `Range: bytes=N-`, N the file's length, so a download that was cut off goes on from where it stopped:

```calx
import std.env.{args}
import std.http.{get_to_file}

fn main() {
    let a = args()
    if a.len() < 2 {
        println("give a URL and a file to download it to")    // out: give a URL and a file to download it to
        return
    }
    var r = get_to_file(a[0].copy(), [], a[1].copy(), 3600000, resume: true, read_timeout_ms: 30000)
    match r.wait() {
        ok(resp) => println("{resp.status} {resp.reason}"),    // 206 Partial Content
        err(e) => println("stopped: {e}; run it again to go on"),
    }
}
```

| Status | The file |
| --- | --- |
| 200 | Written from its start, replacing what it held, also when resuming from a server that doesn't take ranges |
| 206 | Written after what it holds, when its `Content-Range` starts where the file ends, and `Protocol` if it starts elsewhere. `progress` counts the file's bytes too |
| 416 | Left alone: the file is whole already, or longer than what's at the URL |
| Any other | Left alone. The response's `body` has up to 1 MiB of what the server sent |

- A 200 or 206's `body` is empty, and a 200 with no body makes an empty file.
- The file isn't checked against what the server has now, so a resumed file must be the same one. `If-Range`, with the `ETag` the first response gave, makes a server send the whole file if it changed.
- A file that can't be opened or written fails with `File`, with the system's error code. A download that fails partway leaves what it wrote, for `resume` to go on from.
- It panics with `resume` and a `Range` header of the caller's, which it sets itself.

## Uploading a file

`post` and `put` take the body as a `List<u8>`, so a file read with `fs.read` and sent is in memory twice: once in the list, and once more in the request. `post_file` and `put_file` read it from the file as it's sent, with its length as the `Content-Length`, as Python's `requests.post(url, data=open(path, "rb"))` does. A 100 MiB file sent so took 10 MB at most, and with `read` and `post` 210 MB.

```calx
import std.env.{args}
import std.http.{Header, put_file}

fn main() {
    let a = args()
    if a.len() < 2 {
        println("give a file and a URL to PUT it to")    // out: give a file and a URL to PUT it to
        return
    }
    let kind = Header { name: "Content-Type", value: "application/octet-stream" }
    var r = put_file(a[1].copy(), [kind], a[0].copy(), 600000, 1 << 20, read_timeout_ms: 30000)
    match r.wait() {
        ok(resp) => println("{resp.status} {resp.reason}"),    // 201 Created
        err(e) => println("not sent: {e}"),
    }
}
```

- The file is opened as the request starts, so one that's missing or can't be read, or a folder, fails with `File` before anything is sent.
- A redirect that keeps the body, a 307 or 308, sends the file again from its start. One that makes the request a GET sends no body ([what's sent](#whats-sent)).
- The file shouldn't change while it's sent. One that gets shorter fails with `File(0)`; one that gets longer is sent as long as it was when the request started.
- The response is as `post` gives it, with its body at most `limit` bytes, and `progress` counts the response's body, not what has been sent.
- On Linux and macOS libcurl reads it with `CURLOPT_READFUNCTION`, on Windows it's written with `WinHttpWriteData` after the head, on iOS it's an upload task's from the file, and over a [local socket](#local-sockets) it's written in parts after the head.

## Timeouts

`timeout_ms` is for the whole request. Within it, `connect_timeout_ms` limits the connection, TCP and the TLS handshake, and `read_timeout_ms` the longest wait for anything to come once the connection is made, the status line and headers as well as the body, as Java's `setConnectTimeout` and `setReadTimeout` and httpx's `Timeout(total, connect=, read=)` have them. 0, the default, is no limit of its own. A text filter that waits up to 15 s for its connection and 2 s for its answer:

```
var r = post(url, [json], body, 60000, 1 << 20, connect_timeout_ms: 15000, read_timeout_ms: 2000)
match r.wait() {
    ok(resp) => if resp.status != 200 { log("{resp.status} {resp.reason}") },
    err(Error.ConnectTimeout) => log("connect timed out"),
    err(Error.Timeout) => log("read timed out"),
    err(e) => log("{e}"),
}
```

- The connect limit running out is `ConnectTimeout`. The read limit or the whole time running out is `Timeout`, and so is the whole time running out while connecting when there's no connect limit, as before there was one.
- A body that's being sent doesn't count as a wait for something to come.
- A stream takes `connect_timeout_ms` too. Its `timeout_ms` is for the status and headers, and its `read_timeout_ms` for each read of the body.
- On Windows the connect limit is WinHTTP's resolve and connect timeouts, and its receive timeout while `WinHttpSendRequest` makes the TLS handshake. On Linux and macOS it's libcurl's `CURLOPT_CONNECTTIMEOUT_MS`, and the read limit is kept by the transfer thread.
- On iOS, URLSession's request timeout is the longest wait for anything to come, the connection included, so it's the read limit, and the connect limit isn't used.

## Public addresses only

A server that sends requests to URLs its users give it, such as webhooks, link previews or remote fetches, mustn't let them reach its own machine or network. With `public_only`, every connection the request makes, redirects included, must be to a public address, as [`Ip.is_public`](net.md) judges it: not loopback, private, link-local, carrier-grade NAT, documentation, multicast or another of IANA's special-purpose ranges. An IPv4-mapped, NAT64 or 6to4 IPv6 address is judged by the IPv4 address in it.

```
var r = post(hook_url, [json], body, 10000, 1 << 16, redirects: 3, public_only: true)
match r.wait() {
    ok(resp) => log("{resp.status}"),
    err(Error.Connect) => log("nothing answered, or the address isn't public"),
    err(e) => log("{e}"),
}
```

- The address is checked as each connection is made, on the address it's made to, so a name whose DNS answers a public address when an admin saves it and a private one later gets no further. Checking the name first and then making the request leaves that gap.
- One that isn't public fails the request with `Connect` before anything is sent. A host with several addresses is tried on its public ones.
- Such a request neither reuses a kept connection nor leaves one for later requests, and runs on transfer threads of its own, so a redirect can't go over a connection another request made.
- A `local://` URL is never public, so it fails with `Connect`.
- On Linux and macOS, libcurl's `CURLOPT_OPENSOCKETFUNCTION` checks each address before its socket is opened. On Windows and iOS the system's client can't check the address, so a request with `public_only` fails with `Unavailable` there (CLX-695).
- Streams don't take it.

## Trusting given certificates

A server whose certificate comes from an authority of its own, such as a database's, a cluster's or a test server's, isn't one the system trusts. With `trust`, a request trusts the certificates given in place of the system's roots, as Python's `requests.get(url, verify="ca.pem")` and curl's `--cacert` do (CLX-707). Each is PEM text with one or more `-----BEGIN CERTIFICATE-----` blocks, as a `ca.pem` has them.

```
let ca = read_text("ca.pem")! ?? panic("no ca.pem")
var r = get("https://db.internal:8443/health", [], 10000, 1 << 16, trust: [ca])
match r.wait() {
    ok(resp) => log("{resp.status}"),
    err(Error.Tls) => log("not the server we trust"),
    err(e) => log("{e}"),
}
```

- The server's certificate must chain to one of them, with its name and dates right. One that doesn't fails the request with `Tls` before anything is sent.
- Every connection the request makes is held to them, a redirect's to another host too.
- The request takes nothing from one that trusts other roots, or the system's, and gives nothing to one: on Linux and macOS libcurl keeps its connections and TLS sessions apart by their roots, on Windows it has a WinHTTP session of its own and its connection isn't kept, and on iOS it has a URLSession of its own.
- An empty list, the default, is the system's roots.
- Panics if a text has no certificate block, or one isn't base64. A block that isn't a certificate fails the request with `Tls`.
- On Linux and macOS it's libcurl's `CURLOPT_CAINFO_BLOB`, with its CA file and folder unset, so the system's aren't read beside it. A libcurl older than 7.77, or one whose TLS library can't take certificates from memory, fails the request with `Unavailable` rather than trust the system's roots.
- On Windows, WinHTTP still checks the name and the dates, and before the request is sent over a connection the runtime builds the server's chain with a chain engine whose only roots are the given certificates. Such a request is HTTP/1.1, so with `Http2Only` it's `Unavailable`.
- On iOS, SecTrust checks the server's certificate with the given certificates as its only anchors.
- Streams take it too.

## Waking a server's loop

A server's loop that also starts requests would otherwise look at `done` after each `next_event(10)`, and hear of an answer up to 10 ms late, or about 15.6 ms on Windows, whose timer is that coarse. Given the server's `Waker`, the request wakes `next_event` as it finishes, so the loop waits as long as it likes, as asyncio's `wait` returns once a request does:

```
var r = get(url, [], 10000, 1 << 20)
r.wake_on(server.waker()!)
loop {
    _ = server.next_event()
    if r.done() {
        handle(r.wait())
        break
    }
}
```

It wakes it from the thread that finished the request, and at once if it had finished already. A later `wake_on` wakes the `Net` it's given instead. [`std.http.server`](http-server.md#clients-requests-and-programs-on-the-same-loop) has a whole loop.

## Reading a response as it comes

`get` and `post` give the body once it has all come, so a response that never ends, such as an event stream, can't be read with them. `stream_get`, `stream_post` and `stream_request`, with any method, start a request whose status and headers can be read first, then its body a part or a line at a time as it comes, until the server ends it or the program closes it, as Python's `httpx.stream` does. A GET of a live feed, which prints its first lines and stops:

```calx
import std.env.{args}
import std.http.{Header, stream_get}

fn main() {
    let a = args()
    if a.is_empty() {
        println("give the URL of a feed, such as https://stream.wikimedia.org/v2/stream/recentchange")    // out: give the URL of a feed, such as https://stream.wikimedia.org/v2/stream/recentchange
        return
    }
    var s = stream_get(a[0].copy(), [Header { name: "Accept", value: "text/event-stream" }])
    match s.head() {
        ok(head) => println("{head.status} {head.header("content-type") ?? "no type"}"),
        err(e) => {
            println("no response: {e}")
            return
        }
    }
    for _ in 0..5 {
        match s.read_line() {
            ok(some(line)) => println(line),
            ok(none) => break,
            err(e) => {
                println("ended: {e}")
                break
            }
        }
    }
    s.close()    // the server hears the connection close
}
```

A POST is the same, with its body, as an MCP client's `subscriptions/listen` is answered with an event stream:

```
var s = stream_post(url, [Header { name: "Content-Type", value: "application/json" }], request.to_bytes())
let head = try s.head()
while let line = try s.read_line() {
    ...
}
```

| Item | Gives |
| --- | --- |
| `stream_get(url: String, headers: List<Header> = [], timeout_ms: u32 = 30000, read_timeout_ms: u32 = 0, version: Version = Version.Http1, redirects: u32 = 10, connect_timeout_ms: u32 = 0, trust: List<String> = []) -> Stream` | Starts a GET whose body is read as it comes, and gives it at once, while it connects on its own thread. The status and headers may take `timeout_ms` to come; after them there's no limit on how long the body takes or how long it is. With `read_timeout_ms`, a read that waits that long with nothing coming fails with `Timeout`, as httpx's read timeout does, and 0 waits as long as it takes. Panics as `get` does |
| `stream_post(url: String, headers: List<Header>, body: List<u8>, timeout_ms: u32 = 30000, read_timeout_ms: u32 = 0, version: Version = Version.Http1, redirects: u32 = 10, connect_timeout_ms: u32 = 0, trust: List<String> = []) -> Stream` | Starts a POST of `body` whose answer is read as it comes |
| `stream_request(method: String, url: String, headers: List<Header>, body: List<u8>, timeout_ms: u32 = 30000, read_timeout_ms: u32 = 0, version: Version = Version.Http1, redirects: u32 = 10, connect_timeout_ms: u32 = 0, trust: List<String> = []) -> Stream` | Starts a request with [any method](#any-method) whose answer is read as it comes, as httpx's `stream(method, url)`. Panics as `request` does |
| `s.head() -> Head ! Error` | Waits for the status and header lines and gives them, or fails with why no response came: `Timeout` if they didn't come in `timeout_ms`, `ConnectTimeout` if the connection wasn't made in `connect_timeout_ms` |
| `Head { status: u32, headers: List<Header>, version: String, reason: String }`, `head.header(name) -> String?` | As a `Response` has them. On iOS, `version` is `HTTP/1.1` whichever it was, as URLSession says only at the end |
| `s.read() -> List<u8>? ! Error` | All of the body that has come and hasn't been given, waiting for some, or `none` once it has ended |
| `s.read_line() -> String? ! Error` | The next line, without the LF, CRLF or CR that ends it, waiting until it has all come, or `none` once the body has ended. A last line with no end is given as it is. Bytes that aren't UTF-8 are read as U+FFFD |
| `s.ready() -> bool` | Whether `read` would give something, or say the body has ended, without waiting |
| `s.line_ready() -> bool ! Error` | Whether `read_line` would give a line, or say the body has ended, without waiting |
| `s.wake_on(waker: Waker)` | Wakes the `Net` as the headers come, each time some of the body does, and as it ends, for a loop that reads what's `ready` |
| `s.close()` | Closes the connection, whether or not the body has ended, so the server hears the program has stopped. Dropping the stream does the same |

- A read fails with `Protocol` if the connection ended before the body did, as when the server went away. After a `Timeout` from `read_timeout_ms`, it can be read again.
- A stream keeps up to 1 MiB of the body that the program hasn't read, then stops reading from the server until it has, so the server waits for a program that reads slowly, as TCP's window makes it: on Windows its thread waits, and on Linux and macOS libcurl pauses the transfer. URLSession can't make a server wait, so on iOS the body is kept as it comes.
- An HTTP/1.1 stream's connection isn't kept for other requests once it's closed, so closing it always closes the connection, rather than leaving the system's client to read on to the end of a body that may have none.

## HTTP/2

A request is HTTP/1.1 unless its `version` asks for HTTP/2, as Python's `httpx.Client(http2=True)` does. With `Version.Http2`, the client offers HTTP/2 in the TLS handshake (ALPN), and the server chooses: HTTP/2 if it takes it, HTTP/1.1 if it doesn't. `resp.version` says which it was. Several HTTP/2 requests to a host go over one connection at once, each a stream of its own, so the second doesn't wait for the first:

```calx
import std.env.{args}
import std.http.{Header, Request, Version, get}

fn show(r: mut Request) {
    match r.wait() {
        ok(resp) => println("{resp.status} {resp.version} reused={resp.reused} {resp.body.len()} bytes in {resp.timings.total_ns / 1000000} ms"),
        err(e) => println("no response: {e}"),
    }
}

fn main() {
    let a = args()
    if a.is_empty() {
        println("give an https:// URL")    // out: give an https:// URL
        return
    }
    let url = a[0].copy()
    let start = Header { name: "Range", value: "bytes=0-1023" }
    let end = Header { name: "Range", value: "bytes=-1024" }
    var first = get(url, [start], 30000, 1 << 20, version: Version.Http2)
    var last = get(url, [end], 30000, 1 << 20, version: Version.Http2)
    show(mut first)    // 206 HTTP/2 reused=false 1024 bytes in 61 ms
    show(mut last)     // 206 HTTP/2 reused=true 1024 bytes in 58 ms
}
```

| `Version` | Asks for | Python |
| --- | --- | --- |
| `Http1` | HTTP/1.1, the default | `requests`, and `httpx` without `http2` |
| `Http2` | HTTP/2 if the server takes it in the TLS handshake, and HTTP/1.1 if it doesn't, or the URL is `http://`, or the system's client has no HTTP/2 | `httpx.Client(http2=True)` |
| `Http2Only` | HTTP/2 and nothing else. Over `http://` that's h2c, with prior knowledge and no `Upgrade`, and over `https://` a server that doesn't take HTTP/2 is an error | `httpx.Client(http1=False, http2=True)` |

Which systems speak it, through their own clients:

| System | `Http2`, over TLS | `Http2Only` over `http://`, h2c |
| --- | --- | --- |
| Windows 10 1607 and later, and Windows 11 | WinHTTP's HTTP/2 | `Unavailable`: WinHTTP has none |
| Linux | libcurl's, where it's built with nghttp2, as Debian's, Ubuntu's, Fedora's, Arch's and Alpine's are. `curl -V` lists `HTTP2` if so. Without it, `Http2` is HTTP/1.1 and `Http2Only` is `Unavailable` | The same |
| macOS | The system's libcurl, which has HTTP/2 | The same |
| iOS | URLSession's, which picks HTTP/2 itself whenever the server takes it, for `Http1` too, and HTTP/3 where the server offers it | `Unavailable`: URLSession has none |

A server that doesn't take HTTP/2 makes `Http2Only` over `https://` fail: with `Protocol` on Windows, and on Linux and macOS with `Tls`, as libcurl offers only HTTP/2 in the handshake and the server refuses it, or `Protocol` if it answers in HTTP/1.1 all the same. On iOS, where URLSession picks the version, it's `Protocol`. A server that speaks only HTTP/2 answers an HTTP/1.1 request with something that isn't HTTP/1.1, which is `Protocol`; `Version.Http2` is the cure.

HTTP/2 sends header names in lower case. libcurl gives them so, and WinHTTP in its own case, so `resp.header(name)`, which ignores case, finds them on every system.

## Connections

A connection a request opens is kept, and the next request to the same host and port goes over it, as `requests.Session()` and `httpx.Client()` keep theirs: a whole program is one session. `resp.reused` says whether a response came over a connection that was open already. An HTTP/1.1 connection carries one request at a time, so requests at once to a host open one each. An HTTP/2 one carries any number at once, and a request to a host that another is connecting to waits to go over that connection rather than opening its own.

Requests that ask for HTTP/2 never go over a kept HTTP/1.1 connection that an `Http1` request opened, so a server that takes HTTP/2 always gets it from them.

A request with `trust` never shares a connection with one that trusts other certificates, or the system's (see [Trusting given certificates](#trusting-given-certificates)). On Windows and iOS it has a session of its own, with no kept connections.

## Local sockets

A URL `local://NAME/path` sends the request over the [local socket](net.md#local-sockets) `NAME` rather than TCP, to a server such as [`Server.listen_local`](http-server.md#items) gives, as curl's `--unix-socket` does. A program [confined](process.md#confining-it) by `std.process` reaches its parent this way, where it can't reach `127.0.0.1` on Windows (CLX-480).

```
let r = get("local://tool-a_1/status?x=1", [], 5000, 1 << 20)
let containers = get("local://%2Fvar%2Frun%2Fdocker.sock/v1.43/containers/json", [], 5000, 1 << 20)
```

- The name may be percent-encoded, and the request's `Host` is `localhost`. A Unix socket's path, as `std.net` [takes it](net.md#local-sockets), is percent-encoded, as [`std.url`](url.md)'s `encode(path, "")` does, on Windows too (CLX-382).
- It's HTTP/1.1 on a connection of its own, which isn't kept; `Http2Only` gives `Unavailable`, as does iOS.
- A redirect isn't followed, whatever `redirects` says: it's the response, as with `redirects: 0`.
- `Connect` means nothing listens on the name, or this program isn't let in. It's also what a name gives on Linux and macOS when the folder that this user's sockets are in is another user's or open to others.
- `timings` has `connect_ns`, `first_byte_ns` and `total_ns`, and `reused` is false.

## Timings

`resp.timings` is how long each step of the request took, as curl's `-w '%{time_connect}'` and the like give them: each in nanoseconds from the request's start to the end of the step. A step the request didn't take is 0, as resolving, connecting and TLS are on a kept connection, and TLS is over `http://`.

| Field | Until |
| --- | --- |
| `resolve_ns` | The host's address was known. On Windows, 0 too when the system had it already |
| `connect_ns` | The TCP connection was made |
| `tls_ns` | The TLS handshake was done |
| `first_byte_ns` | The response's first byte came. On Windows, its headers, which are mostly in the first packet |
| `total_ns` | The whole body had come |

They come from libcurl, from URLSession's task metrics on iOS, and from WinHTTP's request times on Windows. A Windows whose WinHTTP doesn't give those gives the total alone, and `reused` is false there.

## Forms and file uploads

`Form` is a `multipart/form-data` body, as an HTML form with a file input sends one, and as Python's requests sends `data=` with `files=` (RFC 7578). `post_form` sends it with its `Content-Type`, as an upload API that wants a JSON field and a file expects:

```calx
import std.http.{Form}

fn main() {
    let jar: List<u8> = [80, 75, 3, 4]
    let form = Form.with_boundary("XyZ").field("metadata", "[1]").file("file", "mod.jar", jar)
    println(form.content_type())    // out: multipart/form-data; boundary=XyZ
    println("{form.body().len()} bytes")    // out: 192 bytes
    // var r = post_form(url, [Header { name: "X-Api-Token", value: token }], form, 60000, 1 << 20)
}
```

| Item | Gives |
| --- | --- |
| `Form.new() -> Form` | An empty form whose boundary is 32 hex digits from the system's random generator, as urllib3 makes it |
| `Form.with_boundary(boundary: String) -> Form` | An empty form with this boundary, for a body that comes out the same each time. Panics unless it's 1 to 70 of RFC 2046's characters, letters, digits and `'()+_,-./:=?` and spaces, not ending in a space |
| `form.field(name: String, value: String) -> Form` | The form with a text field added, with no `Content-Type` of its own |
| `form.file(name: String, filename: String, bytes: List<u8>, content_type: String = "application/octet-stream") -> Form` | The form with a file added, its bytes as they are |
| `form.content_type() -> String` | `multipart/form-data; boundary=` and the boundary |
| `form.body() -> List<u8>` | Every part, then the closing boundary |
| `form.boundary() -> String` | The boundary |
| `post_form(url: String, headers: List<Header>, form: Form, timeout_ms: u32, limit: usize, version: Version = Version.Http1, redirects: u32 = 10, connect_timeout_ms: u32 = 0, read_timeout_ms: u32 = 0, public_only: bool = false, trust: List<String> = []) -> Request` | Starts a POST of the form's body with its `Content-Type`, as `post` does. Panics if `headers` has a `Content-Type` of its own |

- A part is written as it's added, so a file's bytes are copied once into the body, and once more by `post_form`'s request.
- A name or filename is quoted with `"`, carriage return and line feed written `%22`, `%0D` and `%0A`, as browsers and urllib3 write them, so neither can end its line early. Other text, UTF-8 too, goes as it is.

## Errors

Why a request got no response, as `Error`:

| Error | When | `{e}` |
| --- | --- | --- |
| `BadUrl` | The URL isn't `http://`, `https://` or `local://`, then a host or socket name, then an optional port and path. It must be printable ASCII, with anything else percent-encoded, and have no user name before the host | not a valid URL |
| `Resolve` | No name server knows the host | can't find the host |
| `Connect` | Nothing answered at the host and port, or on the local socket. Also, with `public_only`, an address that isn't public, or a `local://` URL ([public addresses only](#public-addresses-only)) | can't connect: nothing answered at the host and port |
| `Tls` | The TLS handshake failed, or the system doesn't trust the server's certificate, or with `trust`, it doesn't chain to one of those ([trusting given certificates](#trusting-given-certificates)) | the TLS handshake failed |
| `Timeout` | The response didn't come within the time, or nothing came for `read_timeout_ms` | timed out |
| `ConnectTimeout` | The connection, TCP and TLS, wasn't made within `connect_timeout_ms`. Only a request with a connect limit fails with it | timed out connecting |
| `Protocol` | The server closed the connection early, or what it sent isn't HTTP/1.1 or HTTP/2: an HTTP/2-only server's answer to HTTP/1.1, or something that isn't HTTP at all, such as an SSH server on the port. With `Http2Only`, a server that doesn't take HTTP/2. Also a redirect past the most the request's `redirects` follows | the response ended early, or the server didn't answer in HTTP/1.1 or HTTP/2 |
| `TooLong` | The body is longer than the limit | the body is longer than the limit |
| `Unavailable` | There's no HTTP client on the system that can make the request: on Linux, libcurl isn't installed, or for `Http2Only`, it's built without HTTP/2; on Windows and iOS, `Http2Only` over `http://`, and any request with `public_only`; on Windows, `Http2Only` with `trust`; and `trust` with a libcurl older than 7.77, or one whose TLS library can't take certificates from memory | there's no HTTP client on this system for the request; on Linux, install libcurl |
| `Os(code)` | Something else, with the system's error code | system error 7 |
| `File(code)` | A download's file couldn't be opened or written, or an upload's opened or read, with the system's error code. 0 is an upload's file that got shorter while it was sent | can't read or write the file: system error 2 |

## What's sent

Both clients are set up to send the same request:

- HTTP/1.1, or HTTP/2 when `version` asks for it, with a `User-Agent` of `Calx` unless a header gives another.
- No `Accept` or `Accept-Encoding` header unless the caller gives one, so bodies come back as they are, not compressed. On iOS, URLSession adds `Accept: */*` and an `Accept-Language` of its own where the caller gives none, and `Accept-Encoding` is `identity`, so bodies come back as they are there too.
- The method as it's written, and for every method but GET and HEAD, the body with its `Content-Length`, 0 when it's empty ([any method](#any-method)).
- No proxy.
- Redirects are followed up to `redirects` times, 10 unless the request says, but never from HTTPS to HTTP. One past that many fails with `Protocol`, as requests raises `TooManyRedirects`. After a 303 the request is a GET with no body, unless it was a HEAD, and after a 301 or 302 a POST is too. Any other goes again with its method and body, as the Fetch standard has it.
- With `redirects: 0` none is followed, and the response is the redirect itself ([below](#a-redirect-as-the-response)).
- The fragment, after `#`, isn't sent, as Java and browsers don't send it.

Header values that aren't ASCII are read as Latin-1, as Java reads them, and given as UTF-8.

### A redirect as the response

With `redirects: 0`, a request follows no redirect, and its response is the redirect, with its status, `Location`, `Set-Cookie` and body, as requests' `allow_redirects=False` and httpx's `follow_redirects=False` give it. A test of a sign-in link, whose answer is a redirect that sets the session's cookie, reads it so:

```
var r = get(link, [], 10000, 1 << 20, redirects: 0)
let resp = try r.wait()
println("{resp.status} {resp.header("location")} {resp.header("set-cookie")}")    // 302 some(/account) some(session=…; Path=/; HttpOnly)
```

Every request takes `redirects`, streams too, and on every system: WinHTTP's redirect policy is set to never, libcurl's `CURLOPT_FOLLOWLOCATION` is off, and on iOS URLSession's task delegate turns the redirect down, so URLSession gives it as the response.

## Checked

The [tests](../../tests/std/http.calx) run a server on [`std.net`](net.md) in the same program, and make requests to it on loopback. They check status codes, headers in both directions, POST bodies, a redirect, an empty 204, a body over the limit, a server that never answers, one that doesn't answer in HTTP, and URLs that aren't HTTP. They check that PUT, PATCH, DELETE, OPTIONS and PROPFIND each arrive by their name with their body and `Content-Length`, empty and not, and a DELETE with a body; that a HEAD doesn't wait for the body its `Content-Length` gives; and which method and body go again after a 301, 302, 303 and 307. With `redirects: 0`, a 302 that sets a cookie comes back as itself, with its `Location`, `Set-Cookie` and body, as do a PATCH's 307 and a HEAD's 303, while by default the 302 is followed; and with `redirects: 2`, two redirects are followed and a third fails. They give the same results on Windows and Linux, on libcurl 8.18 and on one older than 8.13, which can't be told to make a 303 a GET. [tests/std/http_local.calx](../../tests/std/http_local.calx) sends a DELETE with a body, an OPTIONS, a HEAD and a streamed PUT over a local socket.

[Others](../../tests/std/http_version.calx) check kept connections and timings over HTTP/1.1, that `Http2` is HTTP/1.1 over `http://`, and, with a server that speaks enough HTTP/2 to answer a GET, that two `Http2Only` requests go over one h2c connection at once, the server answering neither until both have come. WinHTTP has no h2c, so on Windows that part checks that the requests are `Unavailable`, and so does it on iOS.

[tests/std/http_public_only.calx](../../tests/std/http_public_only.calx) checks `public_only` against a server on loopback: a GET by `127.0.0.1` and by `localhost`, a POST, a form, a download and `fetch` each fail with `Connect` and the server takes no connection, while the same GETs without it are answered; and a `local://` URL fails with `Connect`. On Windows the remote ones are `Unavailable`. It checks 90 addresses, every range that isn't public at its ends and the public ones beside them, mapped, NAT64 and 6to4 ones too, against both `Ip.is_public` and the runtime's check.

[tests/std/http_trust.calx](../../tests/std/http_trust.calx) checks `trust` against servers on loopback whose certificates a test authority signed: without `trust` the request is `Tls`; with the authority's it's answered, and with another authority's it's `Tls`, a POST too, which the server never sees. A certificate for another name and an expired one are `Tls` with the authority's. Requests to the same server one after another, trusting the authority, another, the authority and then the system's, are answered, `Tls`, answered and `Tls`, so none takes what the one before took. A redirect to another host whose certificate the authority signed is followed, and one to a host another authority signed for is `Tls`. Both certificates, listed or in one PEM, are each trusted, and so is a stream's. It gives the same results on Windows and Linux. [tests/std/http_trust_panic.calx](../../tests/std/http_trust_panic.calx) checks that text with no certificate panics.

[tests/std/http_download.calx](../../tests/std/http_download.calx) checks downloads to a file over TCP and a local socket: a 300 KB body written whole; a partial file resumed with a 206, and `progress` counting the file's bytes; a file that's whole already, answered with 416 and left alone; a server that answers a range with 200, whose body replaces the part; a 206 that starts elsewhere, which is `Protocol`; a 404, which leaves no file and has its body; an empty 200, which makes an empty file; and a folder that isn't there, which is `File`.

[tests/std/http_upload.calx](../../tests/std/http_upload.calx) checks uploads from a file against a [`std.http.server`](http-server.md) in the same program, by the SHA-256 of what it got: a 3 MB file sent whole by POST and PUT, with its `Content-Length`; a 307 and a 308, after which the file comes whole again; a 303, after which the request is a GET with no body; an empty file, whose `Content-Length` is 0; a file that isn't there and a folder, which are `File` before any request comes; and the 3 MB file over a local socket.

[tests/std/http_timeouts.calx](../../tests/std/http_timeouts.calx) checks the limits and the reason phrase: a TLS handshake the server never answers, which the connect limit ends as `ConnectTimeout`, for a request and a stream, and the whole time as `Timeout` without one; a server that never answers, which the read limit ends long before the whole time, over TCP and a local socket; a body sent a byte every 120 ms, which a 400 ms read limit lets come; and reasons in ASCII, in Latin-1, and none.

[tests/std/http_stream.calx](../../tests/std/http_stream.calx) checks streams against a server in the same program: a chunked body whose lines are split across chunks and end in CRLF, CR or LF, with a CRLF whose LF comes in the next chunk; a body with a Content-Length read as its parts come, with `ready`; a redirect, with `redirects: 0`, read as the stream's answer, with its headers and body; a POST answered with a stream, which the client closes while the server is still sending, and the server hears the connection close; 8 MiB sent at once, which comes whole and in order while the stream holds 1 MiB of it at a time; headers that never come, which time out; and [server-sent events](http-sse.md). It gives the same results on Windows and Linux. Against the real services, Wikimedia's EventStreams feed was followed over TLS, in HTTP/1.1 and HTTP/2, and a POST to httpbin was read as it came, on both systems.

[tests/std/http_ios.calx](../../tests/std/http_ios.calx) builds std.http's and std.net's tests for the iOS simulator and runs them there, on a Mac with Xcode. Each gives what it gives on the other systems, except for the `Accept` URLSession adds. From the simulator, `https://example.com` gave 200 over HTTP/2 with its timings, and `self-signed.badssl.com` gave `Tls`.

These were also run against the real services, with the same results on both systems:

- Mojang's `hasJoined`, for a player who hadn't joined, gave 204.
- `api.minecraftservices.com/publickeys` gave 200 and its JSON.
- An expired certificate and a self-signed one gave `Tls`.
- A host that doesn't exist gave `Resolve`.
- With `Http2`, a server that takes HTTP/2 gave `HTTP/2`, and two more requests at once went over its connection; one that doesn't, such as `info.cern.ch`, gave `HTTP/1.1`.
- To httpbin.org, a PUT, a PATCH, a DELETE with a body and one without, a HEAD, and a PUT sent on by a 307 each came back with what was sent.

## How it's built

[runtime/calx_http.c](../../runtime/calx_http.c), linked only into programs that call it.

| Part | How |
| --- | --- |
| Windows | WinHTTP, which comes with Windows. The time left is set again before each step, so the timeout is for the whole request. WinHTTP shares kept connections between all of a program's requests, and one that offers HTTP/2 would go over a kept HTTP/1.1 connection, so it requires HTTP/2, unless the host is known not to take it. A server that doesn't fails it, and it's made again in HTTP/1.1, once for the host. While one HTTP/2 request is opening a connection to a host, the others wait for it, as libcurl's `CURLOPT_PIPEWAIT` has them wait. A request with `trust` has a session of its own, in WinHTTP's asynchronous mode, each of its calls waited for |
| Linux and macOS | libcurl, found with `dlopen` when the first request starts, so a program that makes none doesn't need it installed. `libcurl.so.4` is in every major distribution, and every macOS has it. A method other than GET, HEAD and POST is libcurl's `CURLOPT_CUSTOMREQUEST`, which a 303 drops, so the request after it is a GET, as libcurl 8.13's `CURLFOLLOW_OBEYCODE` makes it |
| iOS | URLSession, which iOS has instead of libcurl, on one ephemeral session with no proxy, cookies or cache, and a session like it of its own for a request with `trust`. Each request is a data task, or an upload task for a body from a file, and the session's delegate, on a queue of its own, gathers the response, keeps to the limit and the redirect rules, and finishes the request. That part of the runtime is Objective-C and links Foundation by itself, so an app adds nothing. The app's App Transport Security applies, so a plain `http://` request to a host by name, not an IP address or a `.local` name, needs an exception in its `Info.plist` |
| Threads | On Windows one for each request, joined by `wait`. On Linux and macOS, three for all of them, each with a libcurl multi handle and its connections: one for HTTP/1.1 requests, one for `Http2` over TLS and one for `Http2Only`, so an HTTP/2 request never goes over a kept HTTP/1.1 connection. A libcurl older than 7.28, which has no `curl_multi_wait`, gets one for each request, with no kept connections. Requests are slots in a table, named by an index and a generation, so a response that was taken can't be taken again |

`std.http` is written in Calx over those runtime calls: [std/http.calx](../../std/http.calx).
