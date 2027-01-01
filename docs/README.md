---
title: Calx documentation
description: Index of the Calx docs, the page order, and the rules for writing them.
---

# Calx documentation

These pages are the source for the docs on the Calx website, [calxlang.com](https://calxlang.com/docs/), which is rebuilt from them on every push to main. They read the same here.

## Pages

In reading order:

### Guide

Installing Calx, then learning it by building one small program, `stash`, which keeps count of items from commands it reads:

1. [Install Calx](guide/install.md): one command on Windows, Linux or macOS, the toolchain it brings, checking that it runs a program, staying up to date, completions, uninstalling, and building from source
2. [Getting started](guide/getting-started.md): the program, the `calx` command, values and variables, functions, loops, and the checker's errors
3. [Reading the commands](guide/reading-input.md): standard input a line at a time, optionals and `while let`, and splitting a line into words
4. [What the commands mean](guide/commands.md): commands as an enum, parsing numbers, functions that fail, matching on text, and copying out of a list
5. [The stash](guide/stash.md): a sorted map, parameters that own or change what they're given, `try`, the whole program, and modules
6. [Packages](guide/packages.md): code from another folder or git repository, with `calx.toml`, path and git dependencies, `calx.lock`, builds that work offline, and the C and C++ a package compiles
7. [Coming from Python](guide/from-python.md): the Python a script reaches for next to the Calx that does the same, from text, lists and files to JSON, CSV, the web and dates, and where Calx differs on purpose
8. [A library for C and .NET](guide/native-hosts.md): what a C-ABI library should promise its host, with numbers for handles, statuses, structs that can grow and callbacks that stop when they're told to, and hosts in C and C#
9. [Finding mistakes](guide/finding-mistakes.md): one small program checked with made-up inputs, in every order things can happen in, on a network in memory, and after each change only where it matters
10. [Between two threads](guide/queues.md): a queue with a fixed amount of room between a thread that can't wait and one that may be slow, what goes when it's full, pictures that stay where they are, and ending both without losing anything
11. [A callback that can't wait](guide/callbacks.md): a sound recorder whose callback the compiler checks, what happens when something it calls starts to allocate, samples that stay where they are until the disk is done with them, and how a mistake in that is found

### Reference

What's built, one page per feature:

1. [The calx command](reference/command.md): new, check, build, run, test, replay, eval, fmt, emit-c, `calx analyze`, building with a profile, what a Windows program carries and signing one, how builds stay fast, packages and calx.lock, cleaning, uninstalling, completions, and errors for editors
2. [Editor support](reference/editors.md): VS Code, Zed, Neovim, Vim, Helix, Sublime Text, bat and JetBrains IDEs, and the grammars, error format and formatter other editors can use
3. [Syntax](reference/syntax.md): files, comments, names, keywords, literals, raw strings and operators
4. [Types](reference/types.md): the primitive types, arrays, type aliases, `Copy`, and where the other types are
5. [Variables](reference/variables.md): let, var, constants, assignment, unused names, no shadowing
6. [Integers](reference/integers.md): wrapping, division, shifts and constant expressions, as in Java
7. [Floats](reference/floats.md): IEEE 754 arithmetic and printing, as in Java
8. [Conversions](reference/conversions.md): exact `T(x)`, the named lossy conversions, and `try_from`
9. [Control flow](reference/control-flow.md): if, while, while let, for, `for x in mut xs`, `enumerate`, `zip`, `rev`, `step_by`, iterators, loop, break and continue
10. [Functions](reference/functions.md): parameter modes, named arguments, returns, evaluation order
11. [Closures](reference/closures.md): `|x| expr`, `Fn` bounds, what a closure captures, trailing closures, `map`, `filter`, `sort_by` and the other methods that take one, and their C
12. [Structs](reference/structs.md): fields, defaults, literals and methods
13. [Enums](reference/enums.md): variants with and without data, representations, conversions
14. [Tuples](reference/tuples.md): values grouped by position, and destructuring
15. [Optionals](reference/optionals.md): `T?` instead of null, `??`, `!`, `?.`
16. [Errors](reference/errors.md): functions that can fail, `fail`, `try`, matching `ok` and `err`, `!`, a failing `main`, and their C
17. [Patterns and match](reference/patterns.md): match, exhaustiveness, `if let`, `let ... else`
18. [Strings](reference/strings.md): `str` and `String`, free literals, building, methods, slicing, Java's case mapping and matching
19. [Lists](reference/lists.md): `List<T>`, its methods, indexing, loops and printing
20. [Deques](reference/deques.md): `Deque<T>`, added to and taken from at both ends, its methods, indexing, Java's and Rust's names for them, and its C
21. [Priority queues](reference/priority-queues.md): `PriorityQueue<T>`, least first, its elements in Java's places, its methods, taking out marked elements, Java's names for them, and its C
22. [Boxes](reference/boxes.md): `Box<T>`, one value on the heap so a type can hold itself, its value as the place `b.value`, and its C
23. [Shared values](reference/shared.md): `Shared<T>`, one value that many owners and threads read without copying it, its read-only place `s.value`, and its C
24. [Maps and sets](reference/maps.md): `Map<K, V>` and `Set<T>`, their methods, indexing, loops, deterministic order, `Hash`, and their C
25. [Linked maps and sets](reference/linked-maps.md): `LinkedMap<K, V>` and `LinkedSet<T>`, in the order keys went in, their ends, Java's and fastutil's methods written in Calx, and their C
26. [Sorted maps and sets](reference/sorted-maps.md): `SortedMap<K, V>` and `SortedSet<T>`, in key order, their ends, the nearest keys, ranges, Java's and fastutil's methods written in Calx, and their C
27. [Slot maps](reference/slot-maps.md): `SlotMap<T>` and `Handle<T>`, values reached by handles that go stale when the value is removed, `m[h]` as a place, loops, generations, Rust's names for the methods, and their C
28. [Ownership](reference/ownership.md): `Copy`, moves, views, partial moves, when values are freed, and their C
29. [Arenas](reference/arenas.md): `Arena` and `ArenaList<T>`, lists freed all at once, the rules that keep them safe without lifetimes, parallel loops, and their C
30. [Generics](reference/generics.md): generic functions and types, inference, bounds, `Copy`, `Equal`, `Display`, `Hash` and `JavaHash`, and their C
31. [Interfaces](reference/interfaces.md): methods, constants and defaults, impls, naming the interface, generic interfaces, and operators on a type of one's own
32. [Comparing and printing](reference/comparing.md): the derived `Equal` and `Display`, `==` and `{x}` on every type, and their bounds
33. [Modules](reference/modules.md): files as modules, imports, `pub`, one C file per module, and the modules of packages
34. [Printing and panics](reference/printing.md): print, println, eprint, eprintln, formats such as `{x:.2}` and `{n:>8}`, assert and panic, and `@track_caller`
35. [Unsafe code and C functions](reference/unsafe.md): `unsafe` blocks and functions, raw pointers in values and signatures, null pointers and pointers from addresses, calling C, linking a C library with `@link`, C function values, calling Calx from C with `@export_c`, callbacks on C's threads, and a handle's `drop`
36. [Libraries](reference/libraries.md): `calx build --lib`, `@export`, opening a library while a program runs, types checked down to the fields, and the one runtime they share
37. [Static libraries](reference/embedding.md): `calx build --staticlib`, the C header, `calx_init` and `calx_shutdown`, `@on_load` functions that run as the library loads, panics the host hears of, and linking Calx into a C, C++, Rust or Swift program on each platform, an iPhone too, with `--xcframework`
38. [Attributes](reference/attributes.md): attributes a library defines as Calx functions the compiler runs, their arguments, attributes on fields, the code they generate, the cache, and `calx expand`
39. [Parallel loops](reference/parallel.md): `parallel for` over a range or a list's elements, the capture check, and the same result with any number of threads
40. [SIMD vectors](reference/simd.md): fixed-width 128-bit and 256-bit SIMD vector types, arithmetic, masks, shuffles, loads and stores, and bit-exact floats across x86-64, Arm64 and wasm32
41. [Strictness](reference/strictness.md): the rules that make the checker stricter than Rust's
42. [Contracts](reference/contracts.md): `@realtime`, `@no_alloc`, `@no_blocking`, `@no_hidden_copies`, `@bounded` and `@no_panic` checked through every call, `@assume` for C functions, what each function can do, and what none of it proves

### Standard library

The `std` modules, one page each ([modules](reference/modules.md#the-standard-library)):

1. [std.io](std/io.md): standard input and output as bytes, standard input a line at a time, and `Reader` and `Writer`, what files, connections, compressors and archives stream through
2. [std.math](std/math.md): fast math functions, accurate to about half an ULP and the same on every platform
3. [std.java.math](std/java-math.md): math functions with `StrictMath`'s results bit for bit
4. [std.time](std/time.md): a monotonic clock and the wall clock, which only `unsafe` code can read, the local time zone, dates: their arithmetic, strftime and strptime codes and ISO 8601, and the IANA time zones, built in
5. [std.env](std/env.md): the command-line arguments, the environment variables, the system the program runs on, and the user it runs as
6. [std.pool](std/pool.md): the threads `parallel for` runs on
7. [std.net](std/net.md): TCP connections and UDP sockets driven by events, on IOCP, epoll and kqueue, with multicast, IP addresses and the machine's interfaces
8. [std.hint](std/hint.md): `black_box`, `likely`, and `unlikely`, hints to the optimizer for benchmarks and hot branches, and `spin`, one to the processor for a loop that waits
9. [std.text.mutf8](std/text-mutf8.md): Java's Modified UTF-8, as `DataOutputStream.writeUTF` writes it
10. [std.mail](std/mail.md): messages between actors, delivered at the barrier in order of sender, then of sending
11. [std.hash](std/hash.md): MD5, SHA-1, SHA-256, SHA-384, SHA-512, and HMAC, PBKDF2 and HKDF with any of them, as Java's `MessageDigest` and `Mac` and Python's `hashlib` give them, with SHA-1 and SHA-256 on the processor's SHA instructions, and BLAKE2b and BLAKE2s
12. [std.crypto](std/crypto.md): random bytes from the system, AES-CFB8, RSA with keys read from PKCS#8 and PKCS#1 files, argon2id password hashing in PHC strings, Ed25519 signatures, ES256 (ECDSA P-256) signatures, P-256 ECDH, X25519 key exchange, Noise handshakes, and authenticated encryption: ChaCha20-Poly1305, XChaCha20-Poly1305 and AES-GCM
13. [std.zlib](std/zlib.md): zlib, gzip and raw deflate, as Java's `Deflater`, `Inflater` and GZIP streams write and read them
14. [std.http](std/http.md): HTTP and HTTPS requests with any method on the system's own client, each on a thread of its own, `fetch`, which waits for one, for scripts, `multipart/form-data` forms for uploads, and responses read as they come, a part or a line at a time
15. [std.lz4](std/lz4.md): LZ4 block streams, as lz4-java's `LZ4BlockOutputStream` and `LZ4BlockInputStream` write and read them
15. [std.cbor](std/cbor.md): reads and writes CBOR values and sequences with bounds on size and nesting
15. [std.msgpack](std/msgpack.md): reads and writes MessagePack values, including timestamps, with per-message limits
15. [std.snappy](std/snappy.md): compresses raw blocks and checksummed streams and limits the size of decoded output
16. [std.thread](std/thread.md): threads for services, which only `unsafe` code starts, the typed queues they talk through, and sleeping
17. [std.meta](std/meta.md): declarations as data, and the code an attribute gives back
18. [std.fs](std/fs.md): files and directories, read and written whole or in parts in place, copied, walked and found by globs, with atomic renames, locks, the current folder, absolute and real paths, temporary directories, and the room on a disk
19. [std.build](std/build.md): the program's build ID, which changes exactly when its code does, for keying caches
20. [std.term](std/term.md): the terminal's size, raw input a key at a time, and the text that puts it back however the program ends
21. [std.process](std/process.md): starting other programs, with their arguments, folder, environment, input, output and timeouts, talking to one while it runs, several at once, confined to the folders they're given, finding them, and the CPU time and memory they used; and this process's memory, CPU time and processors, and `exit`
22. [std.text.utf8](std/text-utf8.md): bytes that may not be UTF-8 as text, with U+FFFD in their place, as Java reads them or as Python, Rust and browsers do
23. [std.palette](std/palette.md): Minecraft's paletted containers, a chunk section's block states and biomes, grown, sent, saved and loaded as Java Edition 26.3 does them
24. [std.zip](std/zip.md): zip archives read from memory or an open file and written in memory, with Zip64, file modes, and extracting that no path can climb out of
25. [std.tar](std/tar.md): tar archives, plain, gzipped, bzip2'd, xz'd or zstd'd, read and written in memory, or an entry at a time to and from files, sockets and zstd streams: ustar, GNU long names and pax headers, links and modes
26. [std.memory](std/memory.md): giving the system back the memory freed values held with `trim`, `swap` and `replace` for values where they are, atomic memory fences, `uninit` stack scratch values, and `Global`, one value of a type for the whole process, which C's callbacks reach
27. [std.path](std/path.md): paths as text, joined, taken apart, normalized and matched against globs such as `src/**/*.calx`, with Windows drives and shares
28. [std.json](std/json.md): JSON parsed into a tree with the line and column of any mistake, read by JSON Pointers, written compact or indented with keys in order or sorted, exact 64-bit integers, and `@json`, which reads and writes a struct from its fields' types
29. [std.regex](std/regex.md): regular expressions in Rust's syntax, found, counted, captured, replaced and split in time linear in the text, with Unicode classes and case folding; and Python's `re` as it is, with `Regex.python`
30. [std.cli](std/cli.md): `@cli`, which reads a program's command-line options, flags and arguments into a struct, with `--help` written from its docs, and commands with options of their own
31. [std.random](std/random.md): random numbers from a seed, the same on every system, or seeded from the system: integers, floats, normal values, shuffles, picks and samples
32. [std.bytes](std/bytes.md): bytes as hex, base64 and base32 and back, finding bytes in bytes, and numbers read from and written to bytes in either byte order
33. [std.bigint](std/bigint.md): integers of any size, with the arithmetic operators, powers, roots, gcd, and text in any base
34. [std.stats](std/stats.md): means, medians, quantiles, modes, variances, standard deviations, correlation and linear regression, as Python's `statistics` gives them to the last bit
35. [std.diff](std/diff.md): the fewest changes between two lists with Myers' algorithm, and unified diffs of text as `diff -u` writes them
36. [std.decimal](std/decimal.md): decimals of any precision, as Python's `decimal` module has them, with exact money arithmetic, every rounding, and correctly rounded roots, exponentials, logarithms and powers
37. [std.image](std/image.md): images read from PNG, JPEG and ICO files, resized, blurred, cropped, turned, drawn on with lines, shapes and text, blended, quantized and written back, with Pillow's pixels and Pillow's JPEG bytes
38. [std.image.png](std/image-png.md): PNG files read and written as libpng does it, every color type and bit depth, interlaced or not
39. [std.image.jpeg](std/image-jpeg.md): JPEG files read as libjpeg-turbo reads them, baseline and progressive, and written byte for byte as Pillow writes them
40. [std.url](std/url.md): percent-encoding and form bodies as Python's `urllib.parse` gives them, and URLs taken apart, put back together and joined as RFC 3986 says, or exactly as Python's `urlsplit` and `urljoin` do
41. [std.uuid](std/uuid.md): UUIDs at random, from a name, and as Java's `nameUUIDFromBytes` makes them, read and written as text and bytes
42. [std.csv](std/csv.md): CSV read as Python's `csv.reader` and `DictReader` read it, quirks included, a row at a time or all at once, and written as `csv.writer` writes it
43. [std.xml](std/xml.md): XML read into a tree as Python's ElementTree reads it, with the line and column of what isn't well-formed, elements found by ElementTree's paths, and trees written back plain or indented
44. [std.html](std/html.md): HTML text escaped, and its character references read back with every name HTML5 has, exactly as Python's `html.escape` and `html.unescape` do, and HTML read into its tags, attributes, text and comments, exactly as Python's `html.parser` reads it
45. [std.sqlite](std/sqlite.md): SQLite databases as Python's `sqlite3` reads and writes them, with SQLite built in: SQL with parameters, rows of typed values, transactions, and prepared statements kept for the next run
46. [std.unicode](std/unicode.md): text normalized to NFC, NFD, NFKC or NFKD, as Python's `unicodedata.normalize` and `is_normalized` give it, with Unicode 16's tables, and combining classes
47. [std.toml](std/toml.md): TOML 1.0 config files read as Python's `tomllib` reads them, with the line and column of any mistake, written back byte for byte as tomli-w writes them, and `@toml`, which reads a config straight into a struct
48. [std.textwrap](std/textwrap.md): text wrapped and filled to a width, shortened, dedented and indented, exactly as Python's `textwrap` does it, with its settings
49. [std.shell](std/shell.md): command lines split into words as a POSIX shell reads their quotes and escapes, and words quoted and joined back, exactly as Python's `shlex.split`, `quote` and `join` do it
50. [std.ini](std/ini.md): INI files read, given and written exactly as Python's `configparser` does it, with sections, comments, values on several lines, `[DEFAULT]`, `%(name)s`, and the line of any mistake
51. [std.http.server](std/http-server.md): a small HTTP/1.1 server for scripts, as Python's `http.server` is, with each request handed to the program in turn, a folder served as `python -m http.server` serves it, and pushes to a browser over WebSockets or a stream of events
52. [std.yaml](std/yaml.md): YAML read into a tree as PyYAML's `safe_load` reads it, YAML 1.1 and PyYAML's quirks included, with the line and column of any mistake, and written back byte for byte as `safe_dump` writes it, and `@yaml`, which reads a config straight into a struct
53. [std.log](std/log.md): logging as Python's `logging` module does it, messages at a level written in Python's formats with the time, the level and the logger's name, to standard error or a file, set up once with `config`
53. [std.metrics](std/metrics.md): writes counters, gauges and histograms in the Prometheus text format
53. [std.otel](std/otel.md): reads and writes trace IDs and prepares spans for an OTLP/HTTP request
54. [std.xz](std/xz.md): .xz, .lzma and .lz files decompressed as Python's `lzma.decompress` reads them, every filter and check, and .xz and .lzma files compressed at `xz`'s presets, both on all the processors, whole or a piece at a time
55. [std.zstd](std/zstd.md): Zstandard files decompressed as Python's `compression.zstd` reads them, with checksums, skippable frames and dictionaries, compressed at `zstd`'s levels, with or without a dictionary, big ones on all the processors, dictionaries trained from samples, and both a piece at a time
56. [std.font](std/font.md): TrueType and OpenType fonts and collections read as FreeType reads them, glyphs drawn antialiased by the exact area they cover, and text measured and drawn on images, as Pillow's `ImageFont` and `ImageDraw.text` do
57. [std.wave](std/wave.md): WAV files read as Python's `wave` module reads them and written byte for byte as it writes them, floats too, with their samples as numbers instead of `struct.unpack`
58. [std.text.python](std/text-python.md): Python's `repr` of strings and floats, `str.isprintable`, `str.isspace` and `str.lower`, as CPython 3.14 gives them, for messages that quote values as Python does
59. [std.json.schema](std/json-schema.md): JSON Schema checked as Python's jsonschema checks it, drafts 3 to 2020-12, with the same errors, messages, paths and order, and `$ref`s found as the referencing library finds them
60. [std.unicode.names](std/unicode-names.md): Unicode 16's character names, a rune's name and the runes a name or alias stands for, as Python's `unicodedata.name` and `lookup` give them, and as Java's `Character.getName` and `codePointOf` do
61. [std.nbt](std/nbt.md): Minecraft's NBT read and written as vanilla 26.3's `NbtIo` does it, files gzipped, zlib-compressed or plain, tags changed in place, SNBT read, shown and laid out, and NBT paths, as vanilla does, and FTB's SNBT as FTB Library does
62. [std.nbt.region](std/nbt-region.md): Minecraft's region files read and written as vanilla 26.3's `RegionFile` reads and writes them, chunks in each compression, chunks in files of their own, and broken chunks, read as vanilla reads them
63. [std.http.websocket](std/http-websocket.md): a WebSocket client, `ws://` and `wss://` with the system's own TLS, text and binary messages sent and received, with pings and closes answered on a thread of its own, and pings of its own that notice a dead connection, as Python's `websockets` connects
64. [std.signal](std/signal.md): Ctrl+C, SIGTERM, SIGHUP, Windows' console close and shutdown, and a service's stop, handled by the program as Python's `signal.signal` handles them, with a server's event loop woken to stop cleanly, and a program run as a Windows service
65. [std.keyring](std/keyring.md): passwords and tokens kept in the system's own credential store, Credential Manager, the Keychain or the Secret Service, by service and account, as Python's `keyring` keeps them, with `Unavailable` where there's none, as on a headless server, and on macOS and iOS a `Store` with a keychain access group an app shares with its extensions and an access class readable while the device is locked
66. [std.bz2](std/bz2.md): bzip2 files decompressed as Python's `bz2.decompress` reads them, every stream in a file and randomised blocks too, with the same errors, and compressed byte for byte as `bz2.compress` writes them, several blocks at once
67. [std.net.mdns](std/net-mdns.md): services announced and found on the local network with mDNS and DNS-SD, as Python's `zeroconf` and Bonjour do, beside the system's own responder, so Bonjour, avahi and Windows find what it announces
68. [std.http.sse](std/http-sse.md): server-sent events read as they come over a `std.http` stream, as a browser's `EventSource` and Python's `httpx_sse` read them, with multi-line data, IDs, retry times, and reconnects that send `Last-Event-ID`
69. [std.c](std/c.md): C's names for its types, such as `c.int`, C strings, and C libraries opened while the program runs, by path or by name, and the addresses of their functions, which `to_fn` makes callable, as Python's `ctypes.CDLL` opens them, in programs and static libraries alike
70. [std.panic](std/panic.md): what a thread was doing when it panicked, from frames it pushes around its work, and a program's panic hook, on a thread of its own, which runs before the program ends, crashes such as SIGSEGV included, as Python's `sys.excepthook` and `faulthandler` do, and `isolate`, which catches a panic around code that can't change anything outside it and gives it back as an error
71. [std.crypto.pkcs12](std/crypto-pkcs12.md): PKCS #12 files, `.p12` and `.pfx`, read with their password as Java's keystore and Python's `cryptography` read them: each private key as PKCS#8 with its certificate chain, under PBES2 with AES or triple DES, or the legacy triple DES, RC2 and RC4
72. [std.crypto.hpke](std/crypto-hpke.md): hybrid public key encryption (RFC 9180), messages sealed to a public key as MLS seals its secrets, with DHKEM over P-256 or X25519, HKDF-SHA256, -SHA384 or -SHA512, and AES-GCM or ChaCha20-Poly1305, in every mode, and secrets exported from its contexts
73. [std.crypto.mls](std/crypto-mls.md): Messaging Layer Security (RFC 9420), the group key agreement Discord's DAVE is built on: key packages, joining from a Welcome, proposals and commits that add, update and remove members, external senders, the ratchet tree, private messages, and secrets exported from each epoch, in cipher suites 1, 2 and 3
74. [std.opus](std/opus.md): the Opus codec, as Python's `opuslib` gives it, with libopus built in: packets decoded and encoded in SILK, CELT and hybrid, packet-loss concealment and in-band FEC, and Ogg Opus files, voice notes and recordings, read and written, a packet at a time too
75. [std.ogg](std/ogg.md): Ogg files, the container of Opus, Vorbis and FLAC: pages read and written with their CRCs, and the packets they carry put back together, as libogg does it
76. [std.crypto.dave](std/crypto-dave.md): Discord's audio and video end-to-end encryption, DAVE protocol version 1: the MLS session with the voice gateway over its binary opcodes, each sender's key ratchet, and the frame encryptor and decryptor, as Discord's libdave has them
77. [std.plugin](std/plugin.md): isolated plugin heaps and tick budgets. [std.registration](std/plugin.md#registration-slots) keeps handles assigned at load for native and wasm32 callbacks
78. [std.plugin.file](std/plugin-file.md): a plugin library's descriptor head, `abi_version`, `struct_size`, `trusted_required` and `fuel`, read from its bytes without loading or running it
79. [std.build_info](std/build-info.md): what a program was built from, the commit, branch and Calx version, and when, so it can say which build it is
80. [std.stacks](std/stacks.md): the calls each of the program's threads is in, read while it runs, for a program that has to say what it's stuck on, as Java's `jstack` and Python's `faulthandler.dump_traceback` give them, and an end to the program that works whatever its threads are doing
81. [std.net.tls](std/net-tls.md): a client's side of TLS for any protocol, as Python's `ssl` gives one: a connection to a host and port on the system's own TLS, with its certificate checks, whose bytes are the program's own
82. [std.check](std/check.md): tests that hold for many made-up inputs, `@property` and `@arbitrary`, failing ones made small, and tests made of steps
83. [std.model](std/model.md): every state a small system can get into, the fewest steps to one that shouldn't be, and the real code taken through the same steps
84. [std.schedule](std/schedule.md): a program's threads run in every order that can matter, or in many at random, and the order that fails taken again
85. [std.sim](std/sim.md): a clock, chance, files and a network as interfaces, with ones in memory that a test decides, down to a power cut and a lost packet
86. [std.replay](std/replay.md): a log of what a program was told by the world outside, which runs it again the same way and says where a run first differs
87. [std.sync](std/sync.md): events and sets of them, stop tokens, waits on a word in memory, and locks whose order a debug build checks
88. [std.ring](std/ring.md): a ring one thread puts items in and another takes them from, with no lock, allocation or wait on either side, for threads that can't be late
89. [std.bounded](std/bounded.md): a list and a deque with room for a fixed number of items, which give back the one past it instead of growing
90. [std.buffers](std/buffers.md): a pool of aligned buffers that go to other threads and to devices, and come back when the last of them is done
91. [std.stage](std/stage.md): a queue with room for a fixed number of items between two steps, with a policy for when the second falls behind
92. [std.workers](std/workers.md): a group of threads that ends before whoever made it goes on, with stopping, draining in order, and panics reported
93. [std.probe](std/probe.md): what a part of a program makes its thread do, counted as it runs: memory taken and given back, locks, waits and calls to the system, to test a function held to a contract
94. [std.kernels](std/kernels.md): loops over whole lists that become vector code and give the same bits everywhere: mixing and converting audio, BGRA to NV12 and I420, moving points, finding overlapping boxes, and palettes
95. [std.layout](std/layout.md): tables of structs laid out as rows, columns or blocks, with the fields a loop seldom reads kept apart, and cells that keep each thread's writes off the others' cache lines
96. [std.blocks](std/blocks.md): parallel sums, fills and collected lists whose result never depends on the number of threads, and a grain that keeps small jobs where they're called
97. [std.observe](std/observe.md): counters for what only a running program can say, its slowest turns, how full its queues got, how evenly threads shared work and how much was copied, as text or JSON
98. [std.text.utf16](std/text-utf16.md): text as UTF-16 units, for Windows' `W` functions and hosts in C#, Java or JavaScript, with a lone surrogate refused or replaced

### Java compatibility

Hash tables that iterate in exactly the order Java's or fastutil's do, for code ported from Java whose results depend on it. They're in the reference too, but most programs want [`Map` and `Set`](reference/maps.md):

1. [Java's hash maps](reference/java-maps.md): `JavaHashMap<K, V>` and `JavaHashSet<T>`, in Java's order, `JavaHash`, Java's methods written in Calx, and their C
2. [fastutil's hash maps](reference/fastutil-maps.md): `OpenHashMap<K, V>` and `OpenHashSet<T>`, in fastutil's order, which fastutil class each is, fastutil's methods written in Calx, and their C

### Design

1. [Roadmap](roadmap.md): what's built, what's being built now, and what comes after
2. [Calx spec](CALX_SPEC.md): the design of every feature that isn't built yet
3. [Faster rebuilds](design-notes/faster-rebuilds.md): what's checked and compiled again after an edit, counted, and eight ideas for doing less, with what was decided
4. [Fewer allocations and copies](design-notes/fewer-allocations.md): what the compiler does so that code allocates and copies less, the generated C for each change and their combined effect on program size, build time and memory

### Performance

1. [Overview](performance.md): the benchmarks Calx is timed on, what each measures, and where to start
2. [Language benchmarks](language-benchmarks.md): Calx against C, Rust, Go and Python on 25 programs, from the Benchmarks Game to JSON, CSV, compression and parallel loops, and how fast each builds and starts
3. [Scripting benchmarks](scripting-benchmarks.md): Calx against Rust and Python on taking text apart, writing numbers, JSON, a tree of files and starting up, with the CPU time and memory each used
4. [Tick-loop benchmark](benchmarks.md): the simulation Calx is timed against Rust on, how it's measured, and how the two versions are kept comparable


## How the docs are organized

| Section | Folder | For | Normative? |
| --- | --- | --- | --- |
| Guide | `guide/` | Learning Calx, in reading order, as tutorials | No |
| Reference | `reference/` | One page per shipped feature: syntax, meaning, examples, errors | Yes |
| Standard library | `std/` | One page per `std` module | Yes |
| Spec | `CALX_SPEC.md` | Features that are designed but not built yet | Yes, until the feature ships |
| Design notes | `design-notes/` | What was measured and decided, and why | No |

A feature lives in exactly one normative place. When it ships, its spec section moves to a reference page, and a link is left behind in the spec.

## Rules

- **Docs ship with the feature.** A change to the language, the compiler's behavior, the standard library or the runtime updates its pages in the same change. A feature without a reference page isn't done.
- **Examples are tests.** From Phase 3, every Calx code block in these docs is compiled by the compiler test suite, and run if it shows output. A block that should fail to compile is marked with the error it must produce.
- **One topic per page.** Each page starts with front matter giving its `title` and `description`, so a site generator can build the website from these files unchanged. The front matter is YAML, so a description with `: ` in it goes in double quotes.
- **Descriptions of 70 to 160 characters.** The description is the page's summary in search results, which cut it off after about 160 characters, so it says what the page is first and stays under that.
- **Relative links only.** Link to other pages by relative path, such as `reference/integers.md`, so the links work both here and on the site.
- **Decisions in parentheses.** Cite a decision from the [decision log](https://github.com/ellipog/calcite/blob/main/docs/decisions.md) as `(D21)` at the end of the sentence it supports, never in a heading or as a word in the sentence. The site leaves these out, since its readers don't have the log beside them, so the sentence has to make sense without one (D180).
- **Written for any program.** The guide, reference and std pages describe each feature for programs in general. Minecraft comes up where a module exists for it, such as `std.palette`, or as one example among others, and "vanilla" and Calcite's own needs stay in the spec (D180).
- **Page order lives here.** When you add a page, add it to the list above.
