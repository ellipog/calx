---
title: std.otel
description: Parse W3C traceparent headers and write OTLP/HTTP JSON trace requests.
---

# std.otel

Use `TraceParent` to carry a trace between operations. Supply the IDs and times yourself. `trace_request` writes the JSON body for a batch of completed spans. The module reads no clock, generates no IDs and sends no data.

## Continue a trace

This example uses fixed test IDs and Unix timestamps. In an application, assign a fresh span ID for each operation. Choose a sampling policy before accepting flags from an incoming request.

```calx
import std.json.{parse}
import std.otel.{Span, SpanKind, TraceParent, trace_request}

fn main() {
    let parent = TraceParent.parse("00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01")!
    let flags: u8 = if parent.sampled() { 1 } else { 0 }
    let current = TraceParent.new(parent.trace_id(), "0000000000000002", flags)!
    println("{current}")    // out: 00-4bf92f3577b34da6a3ce929d0e0e4736-0000000000000002-01

    let span = Span {
        context: current,
        parent: some(parent),
        name: "encode frame",
        kind: SpanKind.Internal,
        start_unix_nano: 1740000000000000000,
        end_unix_nano: 1740000000001400000,
    }
    let body = trace_request("video", "encoder", [span])!
    let id = parse(body)!.pointer("/resourceSpans/0/scopeSpans/0/spans/0/parentSpanId")!
    println(id.as_str()!)    // out: 00f067aa0ba902b7
}
```

## Header values

`TraceParent.parse(text) -> TraceParent?` reads exactly one 55-byte [W3C traceparent version 00](https://www.w3.org/TR/trace-context/#traceparent-header) value. Pass the value without a field name or surrounding whitespace. The 32-digit trace ID and 16-digit span ID must each be nonzero. Both IDs and the two flag digits use lowercase hexadecimal. Malformed values, extensions and other versions return `none`. Handle `none` before using an untrusted header.

`TraceParent.new(trace_id, span_id, flags)` takes the same two ID strings and a `u8`. Use `trace_id()`, `span_id()` and `flags()` to read them. `sampled()` checks bit zero. Formatting with `"{current}"` preserves the whole flag byte and all leading zeros. For a new outgoing header, set only the flags you support.

## Request body

`trace_request(service, scope, spans) -> String ! String` groups the spans in order under one `service.name` resource attribute and one instrumentation scope. The default [OTLP/HTTP trace endpoint](https://opentelemetry.io/docs/specs/otlp/#otlphttp-request) takes a POST to `/v1/traces` with `CONTENT_TYPE` set to `application/json`. The caller handles transport and the response.

| Span fields | [OTLP JSON](https://opentelemetry.io/docs/specs/otlp/#json-protobuf-encoding) |
| --- | --- |
| `context` | Hex `traceId` and `spanId`, plus numeric `flags`. The remote status of the parent is unspecified. |
| `parent` | `some(parent)` writes its `parentSpanId`. Use `none` for a root span, which omits the field. |
| `name`, `kind` | A JSON string and an integer. `SpanKind.Internal`, `Server`, `Client`, `Producer` and `Consumer` map to 1 through 5 [in that order](https://github.com/open-telemetry/opentelemetry-proto/blob/main/opentelemetry/proto/trace/v1/trace.proto). |
| `start_unix_nano`, `end_unix_nano` | `u64` nanoseconds since the Unix epoch become decimal strings in `startTimeUnixNano` and `endTimeUnixNano`. Equal times are allowed. |

The writer rejects empty service, scope or span names, an end before its start, a parent in another trace, and a span that names itself as parent. It accepts an empty list and includes unsampled spans if supplied. The caller chooses which spans to record, ensures ID uniqueness and checks the wider parent graph.

Use stable operation names without private data. Formatting a batch allocates a string, so do it away from a real-time callback. This helper covers trace headers and span bodies only. It has no background exporter, automatic sampling, `tracestate`, baggage, events or custom span attributes.
