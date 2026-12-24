---
title: std.http.server
description: A small HTTP/1.1 and HTTPS server for scripts, as Python's http.server is, which hands a program each request in turn on std.net's event loop and serves a folder as python -m http.server does.
---

# `std.http.server`

A small HTTP/1.1 server for scripts, as Python's `http.server` is. A `Server` takes requests from as many connections as come and hands them to the program one at a time, as `next` gives them. The program answers each with `respond`, or with [`respond_stream`](#sending-a-body-as-its-made) for a body it sends as it makes it. `serve_dir` serves a folder's files, as `python -m http.server` does, and [`calx serve`](../reference/command.md#serving-a-folder) runs it from the command line. It also [pushes to a browser](#pushing-to-a-browser) as things happen: over a WebSocket, as Python's `websockets.serve` does, or as a stream of events, which a browser's `EventSource` reads.

It listens on loopback, `127.0.0.1`, unless it's given another address. So only programs on the same machine reach it, and Windows' firewall doesn't ask about it. It serves [HTTPS](#https) with a certificate and key from PEM files.

```calx
import std.http.{Header, get}
import std.http.server.{Response, Server}

fn main() ! Error {
    var server = try Server.listen(0)    // loopback, on a port the system picks
    // A request to it from std.http's client, in the same program, to show it answering.
    var r = get("{server.url()}hello?name=Ada", List<Header>(), 5000, 1024)
    while not r.done() {
        if let req = server.next(10) {
            let name = if req.query.starts_with("name=") { req.query[5..].copy() } else { String("you") }
            server.respond(req, Response.text("hello, {name}, from {req.path}"))
        }
    }
    let resp = try r.wait()
    println("{resp.status} {String.from_utf8(resp.body) ?? String()}")    // out: 200 hello, Ada, from /hello
}
```

A script's own server is a loop: it takes each request, works out the response, and sends it. Here notes are posted to `/notes`, and the files in `public` are served for everything else:

```
import std.http.server.{Response, Server, from_dir}

fn main() ! Error {
    var server = try Server.listen(8000)
    println("open {server.url()}")
    var notes = List<String>()
    loop {
        if let req = server.next() {
            if req.path == "/notes" and req.method == "POST" {
                notes.push(req.text() ?? String())
                server.respond(req, Response.text("{notes.len()} notes", 201))
            } else if req.path == "/notes" {
                server.respond(req, Response.text(notes.join("\n")))
            } else {
                server.respond(req, from_dir("public", req))
            }
        }
    }
}
```

## Items

| Item | Gives |
| --- | --- |
| `Server.listen(port: u16, host: String = "127.0.0.1") -> Server ! NetError` | A server listening on `port` of `host`. 0 lets the system pick a port, and `""` listens on every address, IPv4 and IPv6, as `python -m http.server` does |
| `Server.listen_local(name: String, allow: List<String> = []) -> Server ! NetError` | A server listening on the [local socket](net.md#local-sockets) `name`, which the confinements in `allow` may connect to too, so a program [confined](process.md#confining-it) by `std.process` reaches it. Its `port` is 0, its `host` the name, its `url()` `local://NAME/`, a path percent-encoded, which [`std.http`](http.md#local-sockets) takes, and each request's `client` is `""` (CLX-480) |
| `server.port: u16`, `server.host: String` | The port and address it listens on |
| `server.max_body: usize` | The longest body it takes, in bytes: 64 MB to start with. A longer one gets `413 Content Too Large` |
| `server.max_buffered: usize` | The most it holds of requests that haven't come whole, over all connections, in bytes: 512 MB to start with ([below](#limits)) |
| `server.max_connections: usize` | The most connections it keeps open, or 0 for no limit, as to start with ([below](#limits)) |
| `server.head_timeout_ms: u64`, `server.body_timeout_ms: u64` | How long a request's first line and headers may take to come, 30 seconds to start with, and how long its body may, 10 minutes. 0 is no limit ([below](#limits)) |
| `server.send_timeout_ms: u64` | How long a client may take nothing of what it's being sent before its connection is closed: 60 seconds to start with, and 0 for no limit ([below](#limits)) |
| `server.headers_first: bool` | Whether `next_event` gives a request that has a body as `Headers` before the body is read. It's `false` to start with ([below](#deciding-before-the-body)) |
| `server.read_body(req: Request, max: usize)` | Reads the body of a request that came as `Headers`, up to `max` bytes. The whole request then comes as `Request` ([below](#deciding-before-the-body)) |
| `server.reading(req: Request) -> bool` | Whether the body `read_body` was called for is still coming ([below](#deciding-before-the-body)) (CLX-895) |
| `server.log: bool` | Whether `serve` prints where it's serving and logs each request to standard error, as Python does: `true` to start with |
| `Server.listen_https(port: u16, cert: Certificate, host: String = "127.0.0.1") -> Server ! NetError` | A server listening as `listen` does, that speaks [HTTPS](#https) with the [`Certificate`](net.md#tls) `cert` (CLX-374) |
| `server.url() -> String` | The address to open in a browser: `http://127.0.0.1:8000/`, or `https://127.0.0.1:8443/` for one from `listen_https` |
| `server.next(timeout_ms: i64 = -1) -> Request?` | The next request, from whichever connection has one, waiting up to `timeout_ms` milliseconds for it, or forever if it's negative. `none` if none came in that time |
| `server.respond(req: Request, res: Response)` | Sends `res` as the answer to `req` |
| `server.respond_file(req: Request, path: String, headers: List<Header> = []) ! FsError` | Sends the file at `path` as the answer to `req`, with `Range` requests answered with the part they ask for, and big files sent by the system from the file ([below](#sending-a-file)) |
| `server.respond_stream(req: Request, res: Response) -> BodyStream` | Answers `req` with `res`'s status and headers, and a body the program sends as it makes it: `Content-Length` bytes if `res` gives one, and in chunks if not ([below](#sending-a-body-as-its-made)) |
| `server.write_body(s: BodyStream, bytes: List<u8>) -> bool`, `end_body(s)` | Sends the next part of the body, or ends it. `false` if it has ended, so nothing was sent |
| `server.can_write(s: BodyStream) -> bool` | Whether less than 1 MiB written to the body waits for the client. When it doesn't, `next_event` gives `Writable(s)` once most of it has gone |
| `server.body_open(s: BodyStream) -> bool` | Whether the body is still being sent: it hasn't ended by `end_body`, its `Content-Length` or its client going |
| `server.serve(dir: String)` | The folder `dir` served on this server until the program is stopped, as `serve_dir` serves it, with its files opened on worker threads and big ones sent by the system from the file ([below](#serving-a-folder)) |
| `server.wake_on_signal() ! NetError` | Stops `next`, `next_event` and `serve` at each signal the program handles with [`std.signal`](signal.md): the first two give `none` while one is pending, and once after each, whichever thread takes it, and `serve` returns ([below](#stopping-cleanly)) |
| `server.waker() -> Waker ! NetError` | A [`std.net.Waker`](net.md) another thread can call `wake()` on, so `next` or `next_event` gives `none` at once, after what's ready, rather than at its timeout ([below](#waking-the-loop-from-another-thread)). WebSocket clients, requests and programs the loop started wake it with it too ([below](#clients-requests-and-programs-on-the-same-loop)) |
| `server.shutdown(timeout_ms: i64 = 5000)` | Closes every connection cleanly, for a server that's stopping, waiting up to `timeout_ms` for what each was sent to go, WebSockets to close with 1001 and files to finish ([below](#stopping-cleanly)) |
| `Request` | `method`, `GET` or `POST` or another, as it was sent. `target`, the path and query still percent-encoded: `/find?q=a%20b`. `path`, decoded, without the query: `/find`. `query`, what's after the `?`, as it was sent. `version`, `HTTP/1.1` or `HTTP/1.0`. `headers: List<Header>`, in the order they came. `body: List<u8>`. And `client`, the address it came from |
| `req.header(name: String) -> String?` | The first header named `name`, in any case |
| `req.text() -> String?` | The body as text, or `none` if it isn't UTF-8 |
| `req.content_length() -> u64?` | How many bytes its body has, as its `Content-Length` says, whether or not it has been read. `none` for one in chunks, and for one with no `Content-Length` |
| `Response` | `status: u16`, `headers: List<Header>` and `body: List<u8>` |
| `Response.new(status: u16, type_name: String, body: List<u8>) -> Response` | A response with `body`, whose `Content-Type` is `type_name` |
| `Response.text(body: String, status: u16 = 200)`, `html`, `json` | A response with `body` as `text/plain; charset=utf-8`, `text/html; charset=utf-8` or `application/json` |
| `Response.error(status: u16, message: String = "")` | A short page saying what went wrong, `404 Not Found`, with `message` under it, escaped |
| `Response.redirect(location: String, status: u16 = 302)` | A redirect to `location` |
| `res.with_header(name: String, value: String) -> Response` | The response with one more header |
| `from_dir(dir: String, req: Request) -> Response` | What Python's `SimpleHTTPRequestHandler` answers `req` with from the folder `dir` ([below](#serving-a-folder)) |
| `serve_dir(dir: String, port: u16 = 8000, host: String = "127.0.0.1") ! NetError` | The folder `dir` served until the program is stopped, as `python -m http.server` serves the folder it's started in, with each request logged to standard error as Python logs it |
| `content_type(name: String) -> String` | The `Content-Type` of a file from its name's extension: `text/html; charset=utf-8` for `.html`, `image/png` for `.png`, and `application/octet-stream` for one it doesn't know |
| `reason(status: u16) -> str` | The reason phrase for a status, as RFC 9110 names it: `Not Found` for 404, or `""` for one it doesn't name |

For [pushing to a browser](#pushing-to-a-browser):

| Item | Gives |
| --- | --- |
| `server.next_event(timeout_ms: i64 = -1) -> ServerEvent?` | The next thing that happens, waiting as `next` does: a request, the headers of one if `headers_first` is on, a WebSocket's message or close, an event stream's end, or a streamed body with room again or whose client went |
| `ServerEvent` | `Request(Request)`, `Headers(Request)`, `Message(ServerSocket, Message)`, `Closed(ServerSocket, u16, String)`, with the code and reason it ended with, `Ended(EventStream)`, `Writable(BodyStream)` or `Gone(BodyStream)` |
| `server.upgrade(req: Request, protocols: List<String> = [], origins: List<String> = []) -> ServerSocket ! UpgradeError` | `req` answered by making its connection a WebSocket, with the first of `protocols` the request offers. A page from another site is turned away unless its origin is one of `origins` ([below](#websockets)) |
| `server.send_text(s: ServerSocket, text: String) -> bool`, `send_binary(s, bytes: List<u8>) -> bool` | Sends a message. `false` if the socket has closed or is closing, so nothing was sent |
| `server.close_socket(s: ServerSocket, code: u16 = 1000, why: String = "")` | Closes the socket with `code` and the reason `why`, once the client answers, or after 5 seconds |
| `server.is_open(s: ServerSocket) -> bool`, `server.protocol(s) -> String?` | Whether neither side has closed the socket, and the subprotocol `upgrade` chose |
| `server.max_message: usize` | The longest message it takes from a WebSocket: 64 MB to start with. A longer one closes the socket with 1009 |
| `server.ping_interval_ms: u64`, `server.ping_timeout_ms: u64` | How often it pings each open WebSocket, and how long a ping waits for its pong before the socket is closed with 1011: 20 seconds each to start with, as Python's `websockets.serve` does. 0 turns pings off, or waits forever ([below](#keeping-sockets-alive)) |
| `server.stream(req: Request, headers: List<Header> = []) -> EventStream` | `req` answered with a stream of events, `text/event-stream`, kept open for `send_event` ([below](#event-streams)) |
| `server.send_event(s: EventStream, data: String, event: String = "", id: String = "") -> bool` | Sends an event: `data`, and the `event` type and `id` if they aren't empty. `false` if the stream has ended |
| `server.end_stream(s: EventStream)` | Ends the stream, closing its connection |
| `ServerSocket`, `EventStream`, `BodyStream` | A WebSocket, an event stream or a streamed body. Each can be copied, compared and kept in a list, and `s.id() -> u32` is a key for a map |
| `UpgradeError` | Why `upgrade` didn't make a WebSocket: `NotWebSocket`, `Version`, `Origin(String)` or `Gone`. `{e}` says it in words |

`Header` is [std.http](http.md)'s, `{ name: String, value: String }`, and `Message` is [std.http.websocket](http-websocket.md)'s, `Text(String)` or `Binary(List<u8>)`.

## How requests come

The server runs on [std.net](net.md)'s event loop, in the thread that calls `next`. `next` reads what has come on every connection, and hands out each request once all of it is there.

- **One answer each.** A request gets one `respond`. Until it does, the next request on the same connection waits, while other connections' requests still come. A program can keep a request and answer it later, after `next` has given others.
- **Kept open.** An HTTP/1.1 connection stays open for the next request, as browsers expect. It's closed after the answer if the request says `Connection: close`, if it came by HTTP/1.0 without `keep-alive`, or if the response has a `Connection: close` header. Requests sent one after another without waiting, as pipelining does, are answered in order.
- **Bodies.** A body comes by `Content-Length` or in chunks, and the request's `body` has all of it, with chunked trailers left out. One in chunks goes by those, whatever its `Content-Length` says. An HTTP/1.1 request that sends `Expect: 100-continue` is told `100 Continue` once its headers are in, so the client sends the body.
- **What `respond` adds.** It adds `Content-Length` unless the response has one or the status has no body (1xx, 204 and 304). It also adds `Date` and `Server: Calx`. A `HEAD` request gets the headers without the body. Line breaks in a header's name or value are taken out, so a value from a request can't start a header of its own.

Some requests are answered by the server itself, without coming from `next`, and their connections are closed:

| Status | When |
| --- | --- |
| `400 Bad Request` | The request line isn't UTF-8, isn't a method, a target and `HTTP/` with two numbers, or is HTTP/0.9. Also a header line with no `:`, a `Content-Length` that isn't a number, two that differ, or chunks that aren't written right |
| `408 Request Timeout` | The request took longer to come than `head_timeout_ms` or `body_timeout_ms` |
| `413 Content Too Large` | The body is longer than `max_body`, or than `read_body` was given |
| `414 URI Too Long` | The request line is longer than 64 KB |
| `431 Request Header Fields Too Large` | A header line, or one after the last chunk, is longer than 64 KB, there are more than 100, or they're over 1 MB together |
| `503 Service Unavailable` | The server holds as much as `max_buffered` of other requests. It has a `Retry-After` of 5 seconds |
| `505 HTTP Version Not Supported` | HTTP/2 or later, which this server doesn't speak |

## Limits

A request is held in memory until all of it has come, and an answer until the system has taken it to send, which goes on as its client reads. So what clients can make a server hold has limits. They're set as fields, at any time:

```calx
import std.http.server.{Server}

fn main() ! Error {
    var server = try Server.listen(0)
    server.max_body = 16 << 20           // the longest body, 16 MB
    server.max_buffered = 128 << 20      // all that's held of requests still coming, 128 MB
    server.max_connections = 1000
    server.body_timeout_ms = 60000       // a minute for a body
    println("{server.head_timeout_ms}")    // out: 30000
}
```

- **`max_buffered`** counts what has come of every request that isn't whole, and what's sent behind one that isn't answered yet. A request whose `Content-Length` says it won't fit beside the others is refused with `503` before its body is read, and one in chunks once it's too much. The others go on. Requests of 64 KB or less have an eighth more to themselves, so they're answered while large ones fill the rest. Where `max_body` is more, that's the limit, or what `read_body` lets a longer body be while that comes. A body as long as the limit fits only when nothing else is held, so a server that takes long ones needs a `max_buffered` well above them, as it has to start with. A whole request is the program's once `next` has given it, and doesn't count. Nor do a WebSocket's messages, which have `max_message` for each socket.
- **`head_timeout_ms` and `body_timeout_ms`** run from the first byte of a request and from the end of its headers. They're for the whole of it, so a client that sends a byte now and then runs out of time as one that stops does. A connection that has sent nothing of its next request can wait for as long as it likes. Time the program spends away from `next` for over a second doesn't count against the client.
- **`max_connections`** counts WebSockets and streams too. When a new connection would pass it, the one that has waited longest for its next request is closed, as HTTP lets a server do at any time. One that hasn't read all of its last answer isn't waiting yet, and one the server has closed counts until the system has taken the last of what it was sent. If none is waiting, the new one is closed without an answer.
- **Behind a request.** A client can send its next request before it has the answer to the last. Once it has sent more than one request can be, its connection is closed, as no client needs to (CLX-791).
- **Answers that aren't read** (CLX-883). While more than 1 MiB of a connection's answers has yet to go, files too, its next request waits, until half of that is left. So a client that sends requests and doesn't read gets no more than about 1 MiB of answers ahead, beside the one that took it past that, and one that reads has its next answer before it's done with the last. Once all of them have gone, the connection keeps a few MiB of their memory at most for the next.
- **`send_timeout_ms`** closes a connection whose client takes nothing of what it's being sent for that long, as nginx's `send_timeout` does, and drops the rest of it. What has reached the client counts, by what [`Net.delivered`](net.md#items) says. One that takes at least about 1,000 bytes a second all along is never closed in the 60 seconds it's set to. Its system says that it has room for more only once it has read a part of its buffer, which took up to 53 seconds at that speed on Linux, so a slower one can look like one that has stopped. One that read fast before has a larger buffer, and a sixteenth of it has to be free on Linux: 400 KB for one of 6 MB, the usual limit, which takes 7,000 bytes a second, and 2 MB for the 32 MB that newer kernels allow. A proxy that sends on to a slow client is such a client too. A server that has those sets a longer time, such as 5 minutes. Time the program spends away from `next` for over a second doesn't count here either. It's for whatever the connection is sent: `next_event` then gives a WebSocket's `Closed` with 1006, an event stream's `Ended` and a streamed body's `Gone`. A video player that has enough for now and stops reading is closed too, and asks for the rest with a `Range` when it goes on. The server looks four times in that long, and every 15 seconds at least, so it can come that much later.

## Deciding before the body

With `headers_first` on, `next_event` gives a request that has a body twice: as `Headers`, once its headers are in, and as `Request`, once its body is. In between, the program looks at who sent it and how long it says it is, and calls `read_body`, with a limit that fits the request, or answers it:

```calx
import std.http.{Header, post}
import std.http.server.{Response, Server}

fn main() ! Error {
    var server = try Server.listen(0)
    server.headers_first = true
    for key in ["secret", "guess"] {
        let auth = Header { name: "Authorization", value: "Bearer {key}" }
        var r = post("{server.url()}upload", [auth], "a file".to_bytes(), 5000, 1024)
        while not r.done() {
            match server.next_event(10) {
                some(Headers(req)) => {
                    if req.header("Authorization") == some("Bearer secret") {
                        server.read_body(req, 64 << 20)
                    } else {
                        server.respond(req, Response.text("who are you?", 401))
                    }
                },
                some(Request(req)) => server.respond(req, Response.text("{req.body.len()} bytes")),
                _ => {},
            }
        }
        let resp = try r.wait()
        println("{resp.status} {String.from_utf8(resp.body) ?? ""}")
    }
    // out: 200 6 bytes
    // out: 401 who are you?
}
```

- **`read_body(req, max)`** goes by `max` alone, so one route can take more than `max_body` and another less. A longer body gets `413`. To say so in its own words, a program compares [`content_length`](#items) with its limit and answers instead (CLX-689); a body in chunks doesn't say how long it is.
- **An answer in place of `read_body`** closes the connection once it has been sent, since what the client still sends is the body nobody wants. A WebSocket can't be made of such a request.
- **`Expect: 100-continue`.** A client that asks before it sends its body is told to go on by `read_body`.
- **No `Request`** comes for one that's refused after `read_body`, or whose client goes before all of it has come. `server.reading(req)` says whether the body is still coming, so a program that takes only so many of a user's bodies at a time keeps those requests, and drops each one it says `false` for.
- **Answer soon.** Until the program has answered `Headers`, the server keeps what comes of the body up to `max_body` and 1 MB more, and then closes the connection. A program that answers from a worker thread, for bodies longer than that, sets `max_body` to the longest it takes.
- **`next` and `serve`** give only whole requests, so `headers_first` changes nothing for them. A request with no body comes as `Request` alone.

## Waking the loop from another thread

A loop that also takes what worker threads send it, through a `Receiver`, would otherwise hear of each only at `next_event`'s timeout: up to 10 ms with `next_event(10)`, and about 15.6 ms on Windows, whose timer is that coarse. A worker that wakes the server after each send is heard at once, so the loop can wait as long as it likes, as Python's asyncio hears `loop.call_soon_threadsafe`:

```calx
import std.http.server.{Server}
import std.net.{Waker}
import std.thread.{Task}

struct Worker {
    out: Sender<String>
    waker: Waker
}

impl Task for Worker {
    fn run(own self) {
        var out = self.out
        out.send("done")
        self.waker.wake()
    }
}

fn main() ! Error {
    var server = try Server.listen(0)
    var results = Receiver<String>()
    _ = unsafe { Thread.spawn(Worker { out: results.sender(), waker: try server.waker() }) }
    loop {
        // Waits until a request or a message comes, or the worker wakes it.
        _ = server.next_event()
        if let r = results.next() {
            println(r)    // out: done
            break
        }
    }
}
```

A wake makes `next` or `next_event` give `none` once what's ready has been given, or makes the next call give it if none is waiting. Wakes that come before a call are one, and every copy of a `Waker` wakes the same server.

### Clients, requests and programs on the same loop

A loop that serves and also reads WebSocket clients it opened, waits for requests it started, or talks to a program it started, gives each of them the server's `Waker` with `wake_on`. Each then wakes `next_event` when something comes, so the loop needn't look at them every few milliseconds, as Python's `selectors` watches every socket and pipe it's given:

| Item | Wakes the server |
| --- | --- |
| [`ws.wake_on(waker)`](http-websocket.md#waking-a-servers-loop) | Each time a message comes, and as the connection opens or ends |
| [`r.wake_on(waker)`](http.md#waking-a-servers-loop) | As the request finishes |
| [`child.wake_on(waker)`](process.md#waking-a-servers-loop) | Each time output or errors come, as its output ends, and as it exits |

Here the server answers its own request, on one thread:

```calx
import std.http.{get}
import std.http.server.{Response, Server}

fn main() ! Error {
    var server = try Server.listen(0)
    server.log = false
    var r = get("http://127.0.0.1:{server.port}/hello", [], 10000, 1 << 20)
    r.wake_on(try server.waker())
    while not r.done() {
        // Waits for a request, or for `r` to finish.
        if let Request(req) = server.next_event() {
            server.respond(req, Response.text("hi"))
        }
    }
    println(String.from_utf8(r.wait()!.body) ?? "")    // out: hi
}
```

Each wakes it at once if what it says has already come. Wakes that come before a call are one, so after `next_event` gives `none`, the loop takes everything that's there: every message with `receive(0)`, every line with `read_line(0)`.

## Pushing to a browser

A page that shows what's happening, such as a server's load or a build's progress, needn't ask again and again. It opens a connection that stays open, and the server sends on it as things happen. `next_event` gives what comes back, beside the requests, so one loop does both:

```calx
import std.http.{Header, get}
import std.http.server.{Server}
import std.http.websocket.{Message, open}

fn main() ! Error {
    var server = try Server.listen(0)
    // A browser's EventSource, played by std.http's client, which takes the whole stream.
    var r = get("{server.url()}ticks", List<Header>(), 5000, 1024)
    while not r.done() {
        if let req = server.next(10) {
            let s = server.stream(req)
            for i in 1..4 {
                _ = server.send_event(s, "tick {i}")
            }
            server.end_stream(s)
        }
    }
    let resp = try r.wait()
    println((String.from_utf8(resp.body) ?? String()).trim().replace("\n\n", " | "))    // out: data: tick 1 | data: tick 2 | data: tick 3

    // A WebSocket, with std.http.websocket's client on a thread of its own.
    let ws = open("ws://127.0.0.1:{server.port}/live")
    try ws.send_text("ping")
    loop {
        match server.next_event(10) {
            some(Request(req)) => {
                let s = try server.upgrade(req)
                println("{server.is_open(s)}")    // out: true
            },
            some(Message(s, Text(t))) => {
                _ = server.send_text(s, "{t} back")
                server.close_socket(s)
            },
            _ => {},
        }
        if let Message.Text(t) = try ws.receive(0) {
            println(t)    // out: ping back
            break
        }
    }
    ws.close()
}
```

A dashboard keeps the sockets it has, and sends to each in turn. `next_event` waits at most a second, so the numbers go out every second whether or not anything came:

```
import std.http.server.{Response, Server, ServerSocket, from_dir}

fn main() ! Error {
    var server = try Server.listen(8000)
    var live = List<ServerSocket>()
    loop {
        match server.next_event(1000) {
            some(Request(req)) => {
                if req.path == "/live" {
                    match server.upgrade(req) {
                        ok(s) => live.push(s),
                        err(e) => eprintln("{req.client}: {e}"),
                    }
                } else {
                    server.respond(req, from_dir("public", req))
                }
            },
            some(Closed(s, _, _)) => live.retain(|x| x != s),
            _ => {},
        }
        let stats = read_stats()    // the program's own
        for s in live {
            _ = server.send_text(s, stats)
        }
    }
}
```

In the page, `new WebSocket("ws://" + location.host + "/live")` connects, and its `onmessage` gets each message. An event stream is `new EventSource("/live")`, with `onmessage`, or `addEventListener(type, ...)` for events sent with an `event` type.

### WebSockets

`upgrade` answers a WebSocket handshake (RFC 6455) with `101 Switching Protocols`, and from then on the connection carries messages.

- **Messages.** Each comes whole from `next_event`, as `Message(s, Text(t))` or `Message(s, Binary(b))`, its frames joined. Text is checked to be UTF-8. `send_text` and `send_binary` send one as a single frame, unmasked, as a server sends it. A message longer than `max_message` closes the socket.
- **Pings and closes.** The server answers a client's ping with a pong of the same bytes, and a client's close with the same code, then closes the connection. It pings each client too, and closes one that doesn't answer ([below](#keeping-sockets-alive)). `close_socket` sends a close and waits for the client's answer, for 5 seconds at most.
- **The end.** Each socket ends with one `Closed`, which carries the code it ended with. That's the client's, or the server's own when the client broke the protocol, and the client is told so in a close:

| Code | When |
| --- | --- |
| The client's, such as `1000` or `1001` | The client closed it, or answered `close_socket`. `1005` is a close that gave no code |
| `1002` | A frame that RFC 6455 doesn't allow from a client: one that isn't masked, has a reserved bit set or an unknown opcode, or is a control frame in pieces or longer than 125 bytes. Also a message's next frame without its first, a new message before the last one ended, or a close with a code a close can't carry |
| `1007` | Text, or a close's reason, that isn't UTF-8 |
| `1009` | A message longer than `max_message` |
| `1011` | The client didn't answer a ping within `ping_timeout_ms`. Its reason is `keepalive ping timeout` |
| `1006` | The connection ended without a close, or the client didn't answer `close_socket` in 5 seconds |

- **Who may connect.** A page in any browser tab can open a WebSocket to any address, a server on loopback included, and its browser sends the page's `Origin`. So `upgrade` turns away a page from another site with `403 Forbidden`, unless its origin is one of `origins`, compared without case, or `origins` has `"*"`. A request with no `Origin` isn't from a page, and a page served by this server has the server's own address as its origin, so both are let in. An origin of `null`, from a page opened as a file, is another site's.
- **Handshakes it turns away.** A request that isn't a WebSocket handshake gets `400 Bad Request`, and one for a version other than 13 gets `426 Upgrade Required`, with `Sec-WebSocket-Version: 13`. `upgrade` fails with why in each case, so the program can log it.
- **Subprotocols.** The client offers them in `Sec-WebSocket-Protocol`. `upgrade` takes the first of `protocols` that the client offered, in the server's order, and `protocol(s)` says which. With none offered or none in common, there's none.
- **No extensions.** It agrees to none, so messages aren't compressed.

### Keeping sockets alive

A client on a phone or a laptop can go without a close: the laptop sleeps, or the Wi-Fi drops. Nothing comes to say so, and without pings the server would keep the socket, and whatever the program queues for it, until the system notices, which can take minutes or hours. So the server pings each open WebSocket every `ping_interval_ms`, and closes one whose client hasn't answered within `ping_timeout_ms`, as Python's `websockets.serve(ping_interval=20, ping_timeout=20)` does:

- **When.** A socket's first ping goes out `ping_interval_ms` after `upgrade`, and each one after that goes `ping_interval_ms` after the last was answered. Each ping carries 4 bytes, and only a pong with the same bytes answers it. A browser answers pings by itself, and so does [std.http.websocket](http-websocket.md)'s client.
- **No answer.** A ping that has waited `ping_timeout_ms` closes the socket: the server sends a close with `1011` and `keepalive ping timeout`, in case the client is still there, closes the connection at once, and `next_event` gives the socket's `Closed` with that code and reason.
- **In the loop.** Pings go out and time out while `next` or `next_event` waits, which wake for them, so a loop that calls either often keeps its sockets alive. A pong that came while the program was busy counts, since the server reads what came before it looks at the time, and a socket that has sent more than one poll reads isn't closed before all of it is read.
- **Setting them.** Both are 20 seconds to start with, and can be changed at any time; the next poll goes by the new values. A `ping_interval_ms` of 0 sends no pings, and a `ping_timeout_ms` of 0 keeps pinging but never closes a socket for not answering.

A server for clients that may sleep for a while, with pings every 20 seconds and a minute to answer:

```
var server = try Server.listen(8000)
server.ping_interval_ms = 20000
server.ping_timeout_ms = 60000
```

### Event streams

`stream` answers a request with `200 OK` and `Content-Type: text/event-stream`, with no length, and the connection stays open for events until `end_stream` or the browser goes. The connection is the stream's alone, and closes when it ends.

- **Events.** `send_event(s, data)` sends `data` as `data:` lines, one for each line of it, which the browser joins with `\n`. With `event`, the event has that type, which `addEventListener` listens for, and with `id`, the browser keeps that id and sends it as `Last-Event-ID` when it connects again, so the server can send what it missed.
- **The end.** Each stream ends with one `Ended` from `next_event`: when the browser closes the connection, or `end_stream` ends it. `send_event` gives `false` after.
- **Headers.** `stream` sends `Cache-Control: no-cache` and the headers it's given. A `HEAD` request gets the head, and its stream ends at once.

An event stream goes one way, from the server, over plain HTTP, and a browser connects again by itself when it's cut off. A WebSocket goes both ways. A browser keeps at most six HTTP/1.1 connections to one server, so a page should open one stream, not one for each thing it shows.

## HTTPS

`listen_https` serves HTTPS, as Python 3.14's `python -m http.server --tls-cert cert.pem --tls-key key.pem` does: TLS 1.3 from [`std.net`'s `listen_tls`](net.md#tls), with a certificate chain and its P-256, RSA or Ed25519 key from PEM files, offering `http/1.1` by ALPN. Everything else is the same: `next`, `respond`, `serve`, WebSockets, which a page opens at `wss://`, and event streams.

```
import std.http.server.{Server}
import std.net.{Certificate}

fn main() ! Error {
    let cert = try Certificate.load("fullchain.pem", "privkey.pem")
    var server = try Server.listen_https(8443, cert, "")    // every address, for the LAN
    println("open {server.url()}")
    server.serve("public")
}
```

- **Files** that `serve` would have the system send from the file go in parts instead, as they're encrypted on the server's thread: 1 MiB at a time, with at most 4 MiB queued on a connection.
- **The certificate** is checked by each client as it checks any: one from a certificate authority, such as Let's Encrypt, is trusted everywhere, and a self-signed one only by a client told to trust it, such as `curl --cacert cert.pem`, or one that pins it. [`std.crypto`'s `X509Builder`](crypto.md#x509-certificates) makes a self-signed one, or an authority's and the certificates its key signs.
- **Clients** need TLS 1.3, which every browser has, and a browser needs a P-256 or RSA key, not an Ed25519 one. A client that only speaks TLS 1.2, as `std.http` on Windows 10 does through WinHTTP, can't connect ([TLS](net.md#tls)).

## Serving a folder

`from_dir(dir, req)` answers as Python's `SimpleHTTPRequestHandler` does:

- **The file.** The request's path is decoded and found under `dir`. A `.` is skipped, a `..` goes up a folder but never above `dir`, and on Windows a part with `\` or `:` is left out, so nothing outside `dir` is served. A path with a zero byte gets `404`.
- **A folder.** A request for a folder without a `/` at its end is redirected to the path with one, with `301 Moved Permanently`, as Python does, so links in the page work. Then its `index.html` or `index.htm` is served, if it has one. Otherwise it gets a page listing what's in it, sorted by name without case, with a `/` after each folder's name and an `@` after each link's.
- **Headers.** A file comes with its `Content-Type`, from `content_type`, and its `Last-Modified` time. It gets `304 Not Modified` if the request's `If-Modified-Since` is the same or later, unless the request has an `If-None-Match`.
- **Ranges.** A file comes with `Accept-Ranges: bytes`, and a `Range` gets the part it asks for, as [`respond_file`](#sending-a-file) sends it.
- **Errors.** A file or folder that isn't there gets `404 File not found`. A method other than `GET` and `HEAD` gets `501`.

`serve_dir`, and `serve` on a server of the program's own, answer as `from_dir` does, but not one at a time:

- **Worker threads.** Files are opened, looked at and read on worker threads, one for each processor up to 8, which hand each answer back to the event loop. So many requests are answered at once, and a slow disk holds up only the requests waiting on it.
- **Big files from the file.** A file of 64 KiB or more isn't read. Its headers go first, then the system sends its bytes from the file, with [`Net.send_file`](net.md#sending-files), so the memory a download takes doesn't grow with the file. A request that comes behind it on the same connection is answered after it, its file queued behind the first. A `HEAD` request gets the file's length without its bytes being read, from `from_dir` too.

They print a first line saying where, and log each request to standard error as Python's `log_message` does, unless `log` is `false`:

```text
Serving HTTP on 127.0.0.1 port 8000 (http://127.0.0.1:8000/) ...
127.0.0.1 - - [08/Nov/2026 12:55:25] "GET / HTTP/1.1" 200 -
```

## Sending a file

`respond_file(req, path)` answers a request in a program's own loop with a file, as Go's `http.ServeContent` does. A video player such as mpv reads a file with `Range: bytes=N-` and seeks with new ranges, and each gets the part it asks for. A part of 64 KiB or more isn't read: its headers go first, then the system sends its bytes from the file with [`Net.send_file`](net.md#sending-files), so a 10 GB file takes no more memory than a small one, and the loop goes on at once.

```
import std.http.server.{Response, Server}

fn main() ! Error {
    var server = try Server.listen(8000)
    loop {
        if let req = server.next() {
            if req.path == "/film.mkv" {
                match server.respond_file(req, "/srv/media/film.mkv") {
                    ok => {},
                    err(_) => server.respond(req, Response.error(404)),
                }
            } else {
                server.respond(req, api(req))    // the program's own
            }
        }
    }
}
```

| Request | Answer |
| --- | --- |
| No `Range` | `200` with the whole file |
| `Range: bytes=N-`, `bytes=N-M` or `bytes=-N`, one range | `206 Partial Content` with that part, its `Content-Range` and `Content-Length`. An end past the file's is cut to it, and `bytes=-N` past its start is the whole file |
| A range that starts past the end, or `bytes=-0` | `416 Range Not Satisfiable`, with `Content-Range: bytes */SIZE` |
| Several ranges, or one that isn't one of those | `200` with the whole file, as RFC 9110 lets a server answer |
| `If-Range` that names another `ETag`, a weak one, or another date than the file's | `200` with the whole file, since the part asked for may be of an older one |
| `If-None-Match` that names the `ETag`, or without one, an `If-Modified-Since` the file hasn't changed since | `304 Not Modified` |
| `HEAD` | The same headers, without the bytes |

- Every answer but a `304` has `Accept-Ranges: bytes`, its `Content-Type` from `content_type`, and its `Last-Modified`.
- `headers` go first in the answer. A `Content-Type` or `Last-Modified` there is used instead of the file's, and `If-Range` and `If-Modified-Since` are compared with that date. An `ETag` there is what `If-Range` and `If-None-Match` are compared with.
- A file that can't be opened, or a folder, fails with its `FsError` before anything is sent, so the program answers it, as with a 404.
- `from_dir`, `serve` and `serve_dir` answer ranges the same way.

## Sending a body as it's made

`respond_stream(req, res)` sends `res`'s status and headers at once, and the body after them as the program makes it, as aiohttp's `StreamResponse` does with `await resp.write(chunk)`. A proxy passes on what comes from upstream as it comes, and a server playing a track while it downloads sends each part as it arrives, rather than waiting for all of it:

```calx
import std.http.{get}
import std.http.server.{Response, Server}

fn main() ! Error {
    var server = try Server.listen(0)
    var r = get("{server.url()}words", [], 5000, 1024)
    r.wake_on(try server.waker())
    while not r.done() {
        if let Request(req) = server.next_event() {
            let s = server.respond_stream(req, Response.new(200, "text/plain", []))
            for word in ["one ", "two ", "three"] {
                _ = server.write_body(s, word.to_bytes())
            }
            server.end_body(s)
        }
    }
    let resp = try r.wait()
    println("{resp.header("transfer-encoding") ?? "no length"}: {String.from_utf8(resp.body) ?? ""}")    // out: chunked: one two three
}
```

- **The length.** With a `Content-Length` in `res`, the body is that many bytes, and ends once they've been written; writing more panics, since the client would read it as the next response. Without one, it goes in chunks, with `Transfer-Encoding: chunked`, until `end_body`. An HTTP/1.0 client doesn't read chunks, so it gets the body until the connection closes, and no `Transfer-Encoding`. A `Transfer-Encoding: chunked` in `res` wins over a `Content-Length` beside it, which is left out, as RFC 9112 says.
- **Writing.** `write_body` queues the bytes and returns at once, so the loop goes on. No bytes send nothing. `res`'s body, if it has one, goes first.
- **Room.** `can_write` says whether less than 1 MiB written to the body is still waiting for the client. When it says no, `next_event` gives `Writable(s)` once all but 512 KiB has gone, as asyncio's `drain()` waits for it, so a program that asks before each part sends as fast as the client reads and no faster. A video player that has enough and stops reading holds the server's memory to that.
- **The end.** `end_body` sends the last chunk, or closes the connection for an HTTP/1.0 client. A body with a `Content-Length` that hasn't all been written closes its connection, so the client sees it was cut short. No event says a body has ended, since the program ended it; `body_open(s)` says whether it still takes bytes, for a body that ended with its last part. The connection's next request comes once the body has ended, as it does after `respond`.
- **A client that goes.** If the client closes the connection before the body ends, `next_event` gives `Gone(s)`, and `write_body` gives `false` from then on. `shutdown` cuts a body short the same way.
- **No body.** A `HEAD` request, and a status that has none (1xx, 204 and 304), get the head alone, with the `Content-Length` if `res` gives one, and the stream has ended at once.

A proxy in front of another server, for a video player that seeks with `Range`, passes each part on while the player has room:

```
import std.http.{Header, Stream, stream_get}
import std.http.server.{BodyStream, Response, Server}

// A client's answer, and the upstream response its body comes from.
struct Relay {
    to: BodyStream
    from: Stream
}

fn main() ! Error {
    var server = try Server.listen(8000)
    let waker = try server.waker()
    var relays = List<Relay>()
    loop {
        // Waits for a request, a client with room again or gone, or an upstream's next part.
        match server.next_event() {
            some(Request(req)) => {
                let range = req.header("Range") ?? String("bytes=0-")
                let up = stream_get("http://127.0.0.1:9000{req.target}", [Header { name: "Range", value: range }])
                match up.head() {
                    ok(head) => {
                        var res = Response { status: u16.wrap(head.status), headers: [], body: [] }
                        for name in ["Content-Type", "Content-Length", "Content-Range", "Accept-Ranges"] {
                            if let v = head.header(name) {
                                res = res.with_header(name, v)
                            }
                        }
                        up.wake_on(waker)
                        relays.push(Relay { to: server.respond_stream(req, res), from: up })
                    },
                    err(e) => server.respond(req, Response.error(502, "{e}")),
                }
            },
            some(Gone(s)) => {
                // The client went, so its upstream is closed.
                for i in 0..relays.len() {
                    if relays[i].to == s {
                        relays.remove(i).from.close()
                        break
                    }
                }
            },
            _ => {},
        }
        // What each upstream has sent, passed on while its client has room.
        var i: usize = 0
        while i < relays.len() {
            var done = false
            while not done and server.can_write(relays[i].to) and relays[i].from.ready() {
                match relays[i].from.read() {
                    ok(some(bytes)) => _ = server.write_body(relays[i].to, bytes),
                    _ => {
                        server.end_body(relays[i].to)
                        done = true
                    },
                }
            }
            // A body with a `Content-Length` ends with its last part.
            if done or not server.body_open(relays[i].to) {
                relays.remove(i).from.close()
            } else {
                i += 1
            }
        }
    }
}
```

`up.head()` waits for the upstream's headers, which holds up the loop for that long; `std.http`'s stream keeps up to 1 MiB the proxy hasn't read, then makes the upstream wait, so neither side's memory grows with the file.

## Stopping cleanly

A server that's asked to stop, by Ctrl+C, by systemd's SIGTERM or by Windows shutting down, should stop taking requests, answer the ones it has, and close its connections, rather than die halfway through an answer. [`std.signal`](signal.md)'s `handle` says the program handles those signals. After `wake_on_signal`, a signal wakes the server's poll, and `next` and `next_event` give `none` while one is pending, so the loop ends. `shutdown` then closes every connection cleanly, as Python's `server_close()` does after `shutdown()`:

```calx
import std.http.{Header, get}
import std.http.server.{Response, Server}
import std.signal.{Signal, handle, raise, take}

fn main() ! Error {
    handle()
    var server = try Server.listen(0)
    try server.wake_on_signal()
    var r = get("{server.url()}hi", List<Header>(), 5000, 1024)
    while let req = server.next() {
        server.respond(req, Response.text("hello"))
        // As if Ctrl+C had been pressed once it had answered.
        _ = raise(Signal.Interrupt)
    }
    println("stopping on {take() ?? Signal.Hangup}")    // out: stopping on interrupt
    server.shutdown()
    let resp = try r.wait()
    println("{resp.status}")    // out: 200
}
```

- **`shutdown(timeout_ms: i64 = 5000)`.** Each connection sends what it was sent before it closes, and a file being sent finishes. A WebSocket is closed with 1001, going away, and waits for the client's close, and an event stream ends. A request handed out and not answered gets no answer, and a connection that comes meanwhile is closed at once. It waits up to `timeout_ms` milliseconds for all of that, or forever if it's negative, then closes what's left, and waits for it to have closed, with [`Net.drain`](net.md#stopping-at-a-signal). The sockets' `Closed` and the streams' `Ended` wait for `next_event`, which gives them once the signal's taken.
- **`serve` and `serve_dir`.** After `wake_on_signal`, a signal stops `serve`: it takes no more requests, waits for its workers to answer those they have, calls `shutdown`, and returns. `serve_dir` doesn't handle signals, so Ctrl+C ends it at once, as it ends `python -m http.server`.
- **Without a signal.** `shutdown` works at any time, for a server a program stops for its own reasons.
- **Servers on several threads.** Each that `wake_on_signal` was called on stops at one signal, though only one thread `take`s it: each server's `Net` hears of it itself, with [`Net.signalled`](net.md#stopping-at-a-signal), so a server doesn't need it to still be pending when its thread looks.

## Where it differs from Python

- **Loopback.** It listens on `127.0.0.1` unless it's given another address, where `python -m http.server` listens on every address.
- **Limits.** Python's server holds nothing of a body until the handler reads it, and waits for it without a limit unless the handler's `timeout` is set. aiohttp reads a body as the handler asks for it. Here a body is read before the program gets it, with [limits](#limits) on how much and how long, and `headers_first` to decide first.
- **Threads.** A program's own loop gets requests one at a time, in the thread that calls `next`, so a slow answer holds up the rest. `serve_dir` reads files on up to 8 worker threads. Python's `ThreadingHTTPServer`, which `python -m http.server` runs, gives each connection a thread. A server is one thread's at a time, as its [`Net`](net.md#threads) is, so a program with servers on several threads makes one on each, and they serve at once; a server can be made on one thread and moved to another, and a [WebSocket client](http-websocket.md) to it can be on any thread.
- **Kept open.** It speaks HTTP/1.1 and keeps connections open. Python's handler speaks HTTP/1.0 unless it's set otherwise, and closes each connection after one answer.
- **Types.** They come from a table of 52 extensions, the same on every machine, and text types are given with `; charset=utf-8`. Python's come from `mimetypes`, which on Windows also reads the registry, so they can differ from machine to machine.
- **Whole files from `from_dir`.** `from_dir` reads a file, or the part a `Range` asks for, whole, so a program's own loop needs that much memory to send it with `respond`. `respond_file` and `serve_dir` have the system send 64 KiB or more from the file, or over HTTPS send it in parts, so neither takes a file's size in memory.
- **Streamed bodies.** aiohttp's `await resp.write(chunk)` waits while the client is behind. `write_body` never waits; `can_write` and `Writable` tell the loop when to go on, so one loop sends many bodies at once.
- **Ranges.** `python -m http.server` ignores `Range` and always sends the whole file. These answer a single range with `206`, as Go's `http.FileServer` does, and several with the whole file.
- **HTTPS.** `listen_https` is Python 3.14's `--tls-cert` and `--tls-key`. It speaks TLS 1.3 alone and takes a P-256 key; Python takes any key OpenSSL reads, and speaks TLS 1.2 too. It has no `--tls-password-file`, as the key isn't encrypted.
- **A zero byte.** A path with `%00` in it gets `404`. Python's handler raises an error at it and closes the connection without an answer.
- **Pages.** Error pages and folder listings are its own short HTML, with the same statuses, links and names as Python's.
- **WebSockets in the loop.** Python's `websockets.serve` runs a coroutine for each connection. Here each socket's messages come from `next_event`, in the one loop, with the requests.
- **Origins.** `websockets.serve` lets a page from any site connect unless it's given `origins`. `upgrade` lets in only the server's own pages and requests that aren't from a page, unless it's given more, since any page a browser has open can reach a server on loopback.
- **Pings.** Both ping each client every 20 seconds to start with, and close one that doesn't answer within 20 seconds. `ping_interval` and `ping_timeout` are seconds, as floats, and `None` turns them off; here they're `ping_interval_ms` and `ping_timeout_ms`, and 0 turns them off. Both send a close with 1011 to a client that didn't answer, but where a `websockets` handler sees `1006`, as no close came back, `next_event` gives `1011` and `keepalive ping timeout`, so a program can tell a client that stopped answering from one whose connection broke.

## Checked against Python

The [tests](../../tests/std/http_server.calx) send requests to a server in the same program, over [std.net](net.md) on loopback. They check:

- bodies by `Content-Length` and in chunks, and `100 Continue`;
- keep-alive, pipelining, `HEAD` and HTTP/1.0;
- each request it refuses;
- `from_dir` on a folder of its own.
- [`respond_file`](../../tests/std/http_respond_file.calx): each form of range, ranges past the end, several ranges and ones it doesn't read, `HEAD`, `If-Range` by date and `ETag`, `If-None-Match`, the program's own headers, a big file's part sent from the file, and a file that isn't there; and with [`serve`](../../tests/std/http_serve.calx), a range of a 9 MiB file sent from the file with a request behind it, and a range past its end.
- [`respond_stream`](../../tests/std/http_respond_stream.calx): chunks, a `Content-Length` that ends the body, an HTTP/1.0 client read to the close, `HEAD` and `204`, the response's own body first, a request sent behind a streamed one, a body cut short, a `Transfer-Encoding` the program gives, an ended body kept while 300 connections come and go, so their ids come back, a client that goes, 48 MiB sent no faster than a client that reads every other round, `shutdown`, and [writing past the length](../../tests/std/http_respond_stream_panic.calx).

- [The limits](../../tests/std/http_server_limits.calx): requests refused and taken at `max_buffered`, by `Content-Length` and in chunks, and its room given back; heads and bodies that stop or trickle past their timeouts, ones that come in time, and a program that's away; small requests beside a body longer than `max_buffered`; which connection makes way at `max_connections`, and that one with an answer to read doesn't; `Headers` answered, read and read past its limit, with and without `Expect: 100-continue`; too much sent behind a request; and the same requests sent whole and a byte at a time.
- [Answers that aren't read](../../tests/std/http_server_unread.calx): 40 requests behind one another from a client that reads nothing, answered only so far, and the rest once it reads; 500 whose answers are read as they come, each the same and in order; an answer, an event stream and a streamed body sent to a client that has stopped reading, each closed at `send_timeout_ms`; and a client that reads slowly, which isn't.

`serve_dir` was also run beside `python -m http.server` 3.14 on the same folder. Both were sent the same 65 requests, and their answers compared:

- **Paths:** files with spaces, `%` and Japanese in their names, folders with and without a `/` and an index, `..`, `//`, `%2f` and `%5c`, `C:/` and missing files.
- **Requests:** `HEAD`, `POST` and `PUT`, `If-Modified-Since` before, after and alongside `If-None-Match`, and broken request lines.
- **Compared:** status, `Location`, `Content-Length`, `Last-Modified`, the type, the body, and each listing's links and names.

They answered the same to all but `/%00`, where Python's handler fails.

[tests/std/http_server_push.calx](../../tests/std/http_server_push.calx) checks the pushes with a client of its own on std.net, which sends what a browser would and frames no browser should:

- **The handshake:** RFC 6455's own example key, whose answer the RFC gives, and the subprotocol chosen.
- **Messages:** echoes, a ping, a message in three frames with a ping between them, and binary messages whose lengths take 16 and 64 bits.
- **Closes:** closes from either side, a client that goes without a close, and a close the client never answers, which ends after 5 seconds.
- **What's turned away:** each frame that breaks the protocol, sent right behind the handshake, a message past `max_message` whole and in parts, and handshakes refused by version and by origin.
- **Event streams:** events with types, ids and lines ending in `\r\n`, `\r` and `\n`, a browser that goes, `end_stream`, and `HEAD`.
- **Its own client:** [std.http.websocket](http-websocket.md)'s client, on a thread of its own, against the server.

On Linux, headless Chrome 157 also loaded a page from the server whose script opened a WebSocket and an `EventSource`, and the two agreed on every point:

- the subprotocol;
- text with `é` in it, a message of 70,000 characters, and binary, both ways;
- the server's close with its code and reason, which Chrome called clean, and Chrome's own close;
- events of several lines, with their types and ids;
- the stream's end when the page closed it;
- a page from `127.0.0.1` turned away at `localhost`, which is another origin.

## Speed

These numbers are from our benchmark, so take them as rough:

- **Machine:** an i9-13900K with other work running, under Windows 11 and under Linux in WSL 2. The server was pinned to the performance cores and the load tool to the efficiency cores. On Linux the same processor numbers were used, though WSL needn't keep them on those cores. Each number is the better of two rounds, taken in turn.
- **Load:** 16 connections kept open at once, from a small load tool written in Rust, on loopback, for 5 seconds a file.
- **Requests:** files served from a folder by `serve`, with logging off.
- **Comparisons**, each with `TCP_NODELAY` set, as Calx sets it, since without it Linux holds back each response 40 ms:
  - Python 3.14's `ThreadingHTTPServer` with `SimpleHTTPRequestHandler`, set to HTTP/1.1 so connections stay open, and logging off;
  - Rust 1.91 with axum 0.8.9 and tower-http 0.6.11's `ServeDir`, built for release on tokio's multi-thread runtime with 8 threads.
- **Memory:** the most the server held at any point across the three files. On Windows that's its working set and its private bytes; on Linux, its resident memory.

| Windows | Calx | Python | Rust |
| --- | --- | --- | --- |
| A 1 KB file, requests a second | 41,000 | 3,620 | 20,200 |
| A 1 MB file | 9,730 | 3,230 | 5,670 |
| A 64 MB file | 83 | 87 | 72 |
| Most memory: working set | 8.2 MB | 59.2 MB | 13.7 MB |
| Most memory: private | 9.4 MB | 53.6 MB | 13.6 MB |

| Linux | Calx | Python | Rust |
| --- | --- | --- | --- |
| A 1 KB file, requests a second | 39,500 | 3,950 | 15,300 |
| A 1 MB file | 15,600 | 2,590 | 3,020 |
| A 64 MB file | 397 | 97 | 58 |
| Most memory: resident | 4.8 MB | 33.8 MB | 23.1 MB |

- **Big files** go from the file to the connection by the system, so they cost Calx no copies and no memory, except on Windows for desktops, as below. Python and Rust read each one through buffers of their own. Before `serve` sent files this way, it did 2,660 1 MB requests a second on Windows, and held 157 MB.
- **A small file** costs its open, its look and its close, which on Windows take most of the time. Each file is opened once, and asked its size and time.
- **Many big files at once on Windows for desktops.** Those editions run only two `TransmitFile` calls at once, and queue the rest. So while two clients of any program on the PC read slowly, the rest would wait for them. [`send_file`](net.md#sending-files) reads a file a part at a time there and sends that, so none of them waits. It's slower: `send_file` over loopback to 1, 2 and 16 clients went at 440 to 850 MB a second in all, where `TransmitFile` went at 800 to 2,300. The Windows rows above were measured while it still used `TransmitFile` for two files at a time. Python reads and sends on 16 threads, which is slower on 1 MB files and about as fast on 64 MB ones. Linux's `sendfile` has no such limit.
