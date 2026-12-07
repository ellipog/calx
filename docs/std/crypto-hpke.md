---
title: std.crypto.hpke
description: Hybrid public key encryption (RFC 9180), messages sealed to a public key with DHKEM over P-256 or X25519, HKDF and AES-GCM or ChaCha20-Poly1305, in every mode, and secrets exported from its contexts, as MLS uses it and Python's pyhpke gives it.
---

# `std.crypto.hpke`

HPKE seals messages to someone's public key. The sender makes a fresh key pair, does a Diffie-Hellman with the recipient's public key, and works the keys of an AEAD out of the secret they share. It sends its new public key, the encapsulation, with what it sealed, and the recipient does the Diffie-Hellman from the other side and opens it. MLS seals its group secrets to each member this way, and TLS's Encrypted Client Hello seals the hello. It gives what Python's `pyhpke` gives.

A suite is a KEM, a KDF and an AEAD. MLS's suite 2, which Discord's voice encryption uses, is DHKEM over P-256, HKDF-SHA256 and AES-128-GCM:

```calx
import std.crypto.hpke.{Aead, Hpke, Kdf, Kem}

fn main() {
    let suite = Hpke { kem: Kem.P256, kdf: Kdf.Sha256, aead: Aead.Aes128Gcm }

    // The recipient's key pair. Its public key goes to whoever will seal to it.
    let key = suite.generate_key()
    let public = suite.public_key(key.public_key().bytes())!

    // Sealed in one go: the encapsulation, and the ciphertext with its 16-byte tag.
    let (enc, sealed) = suite.seal(public, "meet at noon".to_bytes(), info: "app v1".to_bytes())!
    println("{enc.len()} {sealed.len()}")    // out: 65 28

    // Opened with the private key, and the same info and associated data.
    let opened = suite.open(enc.copy(), key, sealed.copy(), info: "app v1".to_bytes())!
    println(String.from_utf8(opened) ?? "")    // out: meet at noon
    println("{suite.open(enc, key, sealed, info: "app v2".to_bytes()) == none}")    // out: true
}
```

A context seals more than one message, each with the next nonce, and both sides can export secrets from it:

```calx
import std.crypto.hpke.{Aead, Hpke, Kdf, Kem}

fn main() {
    let suite = Hpke { kem: Kem.X25519, kdf: Kdf.Sha256, aead: Aead.ChaCha20Poly1305 }
    let key = suite.derive_key("a seed of 32 bytes or more, kept secret".to_bytes())

    let (enc, s) = suite.sender(key.public_key(), info: "chat".to_bytes())!
    var sender = s
    var recipient = suite.recipient(enc, key, info: "chat".to_bytes())!
    let one = sender.seal("one".to_bytes())
    let two = sender.seal("two".to_bytes())

    // Messages open in the order they were sealed.
    println("{recipient.open(two.copy()) == none}")    // out: true
    println("{String.from_utf8(recipient.open(one)!) ?? ""} {String.from_utf8(recipient.open(two)!) ?? ""}")    // out: one two

    // The same secret on both sides, from the same context and length.
    println("{sender.export("file key".to_bytes(), 32) == recipient.export("file key".to_bytes(), 32)}")    // out: true
}
```

| Item | Gives |
| --- | --- |
| `Hpke { kem: Kem, kdf: Kdf, aead: Aead }` | A suite, as `pyhpke`'s `CipherSuite.new(kem, kdf, aead)` |
| `h.generate_key() -> HpkeKey` | A new key pair for the suite's KEM, from the system's random source |
| `h.derive_key(ikm: List<u8>) -> HpkeKey` | The key pair RFC 9180's DeriveKeyPair makes from `ikm`, the same each time. `ikm` should hold 32 bytes of entropy or more |
| `h.private_key(bytes: List<u8>) -> HpkeKey?` | The key in its 32 bytes, as `k.bytes()` gives them; for P-256 a number from 1 to the group's order less 1. `none` otherwise |
| `h.public_key(bytes: List<u8>) -> HpkePublicKey?` | The public key in its bytes: 65 for P-256, 4 then x and y, and a point on the curve, and 32 for X25519. `none` otherwise |
| `h.seal(recipient: HpkePublicKey, plaintext: List<u8>, info: List<u8> = [], aad: List<u8> = []) -> (List<u8>, List<u8>) ! HpkeError` | The encapsulation and the ciphertext, sealed in the base mode in one go, the RFC's SealBase |
| `h.open(enc: List<u8>, key: HpkeKey, ciphertext: List<u8>, info: List<u8> = [], aad: List<u8> = []) -> List<u8>?` | What `seal` sealed, the RFC's OpenBase, or `none` if it doesn't open |
| `h.sender(recipient: HpkePublicKey, info: List<u8> = [], psk: List<u8> = [], psk_id: List<u8> = [], ephemeral_ikm: List<u8> = []) -> (List<u8>, HpkeSender) ! HpkeError` | The encapsulation and a context that seals to `recipient`, in the base mode, or the psk mode with a pre-shared key and its id, as `create_sender_context(pkr, info)`. `ephemeral_ikm` makes the ephemeral key with `derive_key`, as the RFC's test vectors do, and is for tests only |
| `h.sender_auth(recipient: HpkePublicKey, key: HpkeKey, ...)` | The same, authenticated by the sender's `key`: the auth and auth_psk modes |
| `h.recipient(enc: List<u8>, key: HpkeKey, info: List<u8> = [], psk: List<u8> = [], psk_id: List<u8> = []) -> HpkeRecipient ! HpkeError` | A context that opens what the sender's seals, as `create_recipient_context(enc, skr, info)` |
| `h.recipient_auth(enc: List<u8>, key: HpkeKey, sender: HpkePublicKey, ...)` | The same, for what `sender_auth` sealed with `sender`'s key |
| `s.seal(plaintext: List<u8>, aad: List<u8> = []) -> List<u8>` | The next message, sealed with the next nonce. Panics for an export-only suite |
| `r.open(ciphertext: List<u8>, aad: List<u8> = []) -> List<u8>?` | The next message, or `none` if it doesn't open with the next nonce. One that doesn't open leaves the nonce where it was |
| `s.export(exporter_context: List<u8>, len: usize) -> List<u8>`, `r.export(...)` | `len` bytes exported from the context, the same on both sides, the RFC's Export |
| `k.bytes() -> List<u8>`, `k.public_key() -> HpkePublicKey`, `k.kem() -> Kem` | A key's 32 bytes, its public key, and its KEM |
| `p.bytes() -> List<u8>`, `p.kem() -> Kem` | A public key's bytes, as `public_key` reads them, and its KEM |

| Enum | Variants |
| --- | --- |
| `Kem` | `P256`, DHKEM(P-256, HKDF-SHA256), and `X25519`, DHKEM(X25519, HKDF-SHA256) |
| `Kdf` | `Sha256`, `Sha384` and `Sha512`, HKDF with each |
| `Aead` | `Aes128Gcm`, `Aes256Gcm`, `ChaCha20Poly1305`, and `ExportOnly`, a context that only exports |

Each has `id()`, its number in the RFC's registry, and `from_id(id)`. `Aead` has `key_len()` and `nonce_len()`, and `Kem` `public_len()`.

| `HpkeError` | When |
| --- | --- |
| `BadKey` | The encapsulation isn't a public key of the KEM: the wrong length, or for P-256 not a point on the curve |
| `ZeroSecret` | X25519 gave all zeros, as a public key of small order makes it |

- The keys given must be the suite's KEM's, and a pre-shared key needs its id, and an id its key: either mistake panics, since it's the program's.
- A context's nonce is its base nonce xored with a count of the messages it has sealed, so a context seals up to 2^64 - 1, and the recipient opens them in that order. Over a transport that reorders or loses them, seal each with a new encapsulation, or use the exporter for keys of a scheme that carries its own nonces.
- There's no P-384 or P-521 KEM, since std has no such curves. Every other combination of the KEMs, KDFs and AEADs above works.
- The [tests](../../tests/std/hpke.calx) hold all 64 of RFC 9180's test vectors in these suites: the four modes with both KEMs, HKDF-SHA256 and -SHA512, and each AEAD. Every key derives from its ikm, the sender makes the vector's encapsulation from its ephemeral ikm, both sides seal and open its messages at sequence numbers 0, 1 and 256, and both export its values. Then what doesn't open, and the errors.

## How it's built

[std/crypto/hpke.calx](../../std/crypto/hpke.calx), in Calx, written from RFC 9180. The Diffie-Hellman is [`std.crypto`](crypto.md)'s `P256Key.exchange` and `X25519Key.exchange`, the KDF [`std.hash`](hash.md)'s `hkdf_extract` and `hkdf_expand`, and the AEADs `std.crypto`'s `AesGcm` and `ChaCha20Poly1305`, an AES key's round keys worked out once for the context.
