---
title: std.crypto.dave
description: Discord's audio and video end-to-end encryption, DAVE protocol version 1 - the MLS session with the voice gateway, each sender's key ratchet, and the frame encryptor and decryptor, as Discord's libdave has them.
---

# `std.crypto.dave`

Discord's voice and video calls are end-to-end encrypted with DAVE. Each call's members are an MLS group, run with [`std.crypto.mls`](crypto-mls.md), and the voice gateway is its delivery service and its one external sender. The gateway proposes adding and removing members as they connect and leave. Each member commits what it proposed, and the gateway picks the commit that wins. Each sender's media keys come from the group's exporter, and each frame is sealed with AES-128-GCM and an 8-byte tag. Its nonce and readable ranges go in a trailer that ends with `0xFAFA`.

This module is what Discord's libdave does on a client:

- `DaveSession` runs the MLS side over the gateway's binary opcodes.
- `KeyRatchet` gives each sender's keys.
- `FrameEncryptor` seals this member's frames, and a `FrameDecryptor` for each sender opens theirs.

The JSON opcodes, the transitions they announce, and the RTP around the frames are the program's to handle, as libdave leaves them to its clients.

```calx
import std.crypto.dave.{FrameDecryptor, FrameEncryptor, KeyRatchet}

fn main() {
    // In a call, both sides get the sender's ratchet from DaveSession.key_ratchet(user ID).
    let base: List<u8> = [7; 16]
    var encryptor = FrameEncryptor.new()
    encryptor.set_key_ratchet(KeyRatchet.new(base.copy()))
    var decryptor = FrameDecryptor.new()
    decryptor.transition_to_key_ratchet(KeyRatchet.new(base), 0)

    let opus: List<u8> = [0xFC, 0xFF, 0xFE, 0x10, 0x20, 0x30]
    let sealed = encryptor.encrypt(opus.copy())!
    println("{sealed.len()} {sealed[sealed.len() - 2..]}")    // out: 18 [250, 250]
    println("{decryptor.decrypt(sealed.copy(), 20)! == opus}")    // out: true

    // A frame opens once.
    match decryptor.decrypt(sealed, 20) {
        ok(_) => println("opened again"),
        err(e) => println("{e}"),    // out: the frame's nonce was used already, or is too old
    }
}
```

## A call

A client's side of a call, with the gateway's messages:

| From the gateway | Do |
| --- | --- |
| select_protocol_ack (4) with `dave_protocol_version` 1, or dave_protocol_prepare_epoch (24) with `epoch` 1 | `session.init(1, channel ID)`, then send `key_package_message(session.key_package()!)` |
| clients_connect (11), client_disconnect (13) | `add_recognized_user`, `remove_recognized_user` |
| dave_mls_external_sender_package (25) | `session.set_external_sender(payload)` |
| dave_mls_proposals (27) | `session.process_proposals(payload)`, and if that gives bytes, send `commit_welcome_message(bytes)` |
| dave_mls_announce_commit_transition (29) | `session.process_commit(commit)`. If it fails, send dave_mls_invalid_commit_welcome (31), `init` again, and send a new key package. Otherwise send dave_protocol_ready_for_transition (23) |
| dave_mls_welcome (30) | `session.process_welcome(welcome)`, the same way |
| dave_protocol_execute_transition (22) | Give each sender's decryptor `session.key_ratchet(user)` with `transition_to_key_ratchet`, and this member's encryptor its own with `set_key_ratchet`. A transition prepared with ID 0 is executed at once |

`read_gateway_message` takes a binary message apart: its sequence number, opcode, and what follows.

```calx
import std.crypto.dave.{DaveSession, split_commit_welcome}
import std.crypto.mls.{CipherSuite, Credential, ExternalSender, SignatureKey, external_add}

fn be64(n: u64) -> List<u8> {
    var out: List<u8> = []
    for i in 0..8 {
        out.push(u8.wrap(n >> u64.wrap(56 - 8 * i)))
    }
    return out
}

fn main() {
    // What the gateway sends: its external sender, and an Add of each member's key package to
    // the call's group, at epoch 0 while no group is established.
    let gateway = SignatureKey.generate(CipherSuite.P256Aes128GcmP256)
    let sender = ExternalSender { signature_key: gateway.public_key(), credential: Credential.basic([1]) }.bytes()
    let channel: u64 = 555

    var alice = DaveSession.new(10)
    alice.set_external_sender(sender.copy())!
    alice.init(1, channel)
    alice.add_recognized_user(20)
    var bob = DaveSession.new(20)
    bob.set_external_sender(sender.copy())!
    bob.init(1, channel)
    bob.add_recognized_user(10)

    // The gateway proposes adding Bob, and Alice commits it.
    let add_bob = external_add(gateway, 0, be64(channel), 0, bob.key_package()!)!
    var proposals: List<u8> = [0, u8.wrap(add_bob.len() >> 8) | 0x40, u8.wrap(add_bob.len())]
    proposals.extend(add_bob)
    let commit_welcome = alice.process_proposals(proposals)!

    // The gateway announces Alice's commit to her, and sends Bob the Welcome.
    let (commit, welcome) = split_commit_welcome(commit_welcome)!
    match alice.process_commit(commit)! {
        Joined(changes) => println("{changes.len()} members"),    // out: 2 members
        Ignored => println("ignored"),
    }
    _ = bob.process_welcome(welcome)!
    println("{alice.epoch()} {alice.key_ratchet(10)!.base_secret() == bob.key_ratchet(10)!.base_secret()}")    // out: some(1) true
}
```

## Items

| Item | Gives |
| --- | --- |
| `DaveSession.new(user_id: u64) -> DaveSession` | A session for the user, with a new P-256 signature key that it keeps across resets |
| `DaveSession.with_signer(user_id: u64, signer: SignatureKey) -> DaveSession` | The same with a key of the program's, such as a persistent identity's |
| `s.init(version: u16, group_id: u64)` | Starts again for the protocol version and the call's group, the channel's ID. Any group is dropped, and a new leaf and key package are made, with a group of this member alone once the gateway's external sender is known |
| `s.reset()` | Drops the group and everything pending, as a downgrade to version 0 does |
| `s.set_external_sender(payload: List<u8>) ! DaveError` | Takes opcode 25's ExternalSender |
| `s.key_package() -> List<u8> ! DaveError` | This member's key package, bare, as opcode 26 sends it |
| `s.add_recognized_user(user_id: u64)`, `s.remove_recognized_user(user_id: u64)` | Allows a user in the group, or stops allowing one |
| `s.process_proposals(payload: List<u8>) -> List<u8> ! DaveError` | Takes opcode 27: appends the proposals, or revokes those it names, each checked against DAVE's rules. With proposals queued, the commit of them and the Welcome, if it adds members, for opcode 28; with none, empty. A batch that fails leaves the queue as it was |
| `s.process_commit(commit: List<u8>) -> CommitOutcome ! DaveError` | Takes opcode 29's commit: this member's own, if it made it this epoch, or another's, which must commit exactly the queued proposals, by reference. `Joined(changes)`, or `Ignored` while there's no group |
| `s.process_welcome(welcome: List<u8>) -> List<RosterChange> ! DaveError` | Takes opcode 30's Welcome: the group must have the gateway as its one external sender, and only users the call has |
| `s.key_ratchet(user_id: u64) -> KeyRatchet?` | A sender's key ratchet in the current epoch, from `MLS-Exporter("Discord Secure Frames v0", user ID little-endian, 16)` |
| `s.epoch_authenticator() -> List<u8>?`, `s.epoch() -> u64?`, `s.group() -> Group?`, `s.roster() -> List<RosterChange>` | The established group's epoch authenticator, epoch, the group itself, and its users with their signature keys |
| `s.protocol_version() -> u16`, `s.set_protocol_version(version: u16)`, `s.signature_key() -> SignatureKey` | The version in use, and this member's key |
| `KeyRatchet.new(base_secret: List<u8>) -> KeyRatchet` | MLS's hash ratchet from a sender's base secret |
| `r.key(generation: u32) -> List<u8>?`, `r.erase(generation: u32)`, `r.base_secret() -> List<u8>` | A generation's AES-128 key, `none` once erased, and the base secret |
| `FrameEncryptor.new()`, `e.set_key_ratchet(ratchet: KeyRatchet)`, `e.clear_key_ratchet()` | This member's encryptor. A ratchet from a new base secret starts the nonces again from 1 |
| `e.encrypt(frame: List<u8>, codec: Codec = Codec.Opus) -> List<u8> ! DaveError` | The frame sealed: Opus and VP9 frames whole, and a VP8 frame but its payload header, 10 bytes of a key frame and 1 of another |
| `e.encrypt_ranges(frame: List<u8>, ranges: List<(usize, usize)>) -> List<u8> ! DaveError` | The frame sealed with these ranges, offset and size, left readable, for another codec |
| `FrameDecryptor.new()`, `d.transition_to_key_ratchet(ratchet: KeyRatchet, now_ms: u64, expiry_ms: u64 = 10000)` | A sender's decryptor, and a new epoch's ratchet for it. Earlier ones still open frames until `expiry_ms` from `now_ms` |
| `d.transition_to_passthrough(on: bool, now_ms: u64, expiry_ms: u64 = 10000)` | Lets frames that aren't protocol frames through, from now on, or until `expiry_ms` once `on` is false |
| `d.decrypt(frame: List<u8>, now_ms: u64, audio: bool = true) -> List<u8> ! DaveError` | The frame opened, trying the newest ratchet first. Opus's silence passes through |
| `read_gateway_message(bytes: List<u8>) -> GatewayMessage ! DaveError` | Opcode 25, 27, 29 or 30, taken apart |
| `key_package_message(key_package: List<u8>) -> List<u8>`, `commit_welcome_message(payload: List<u8>) -> List<u8>` | The binary messages of opcodes 26 and 28 |
| `split_commit_welcome(payload: List<u8>) -> (List<u8>, List<u8>) ! DaveError` | Opcode 28's commit and Welcome, apart |
| `is_protocol_frame(frame: List<u8>) -> bool` | Whether a frame passes DAVE's protocol frame check |
| `displayable_code(data: List<u8>, len: usize = 30, group: usize = 5) -> String` | Digits for comparing out of band, as DAVE shows an epoch authenticator: 30 of them, in groups of 5 |

| `DaveError` | When |
| --- | --- |
| `Malformed(String)` | The bytes aren't what the protocol sends |
| `Mls(MlsError)` | MLS refused it |
| `Invalid(String)` | The session can't do it now, or it breaks one of DAVE's rules on top of MLS's |
| `MissingKey` | No ratchet is set, or none has the frame's generation |
| `InvalidNonce` | The frame's nonce was used already, or is too far behind |
| `DecryptionFailed` | The frame didn't open with any key |

- Times are in milliseconds, from any clock that only goes forward, such as `std.time`'s `Instant`. Safe Calx can't read the clock, so the program passes the time in.
- The decryptor follows libdave's rules. A generation more than 250 ahead of the newest it has opened is refused, as is one later than 170 frames a second since the ratchet began would reach. Older generations' keys are erased 10 seconds after a newer one opens. The last 1000 nonces skipped stay open for frames that come late.
- H.264, H.265 and AV1 frames need their NAL units and OBUs read for the ranges to leave readable, which this doesn't do. `encrypt_ranges` takes them from a program that does.
- The pairwise verification fingerprint needs scrypt, which std doesn't have yet.
- The [tests](../../tests/std/dave.calx) run three sessions against a gateway made with `std.crypto.mls`. The first group is made from two members' pending groups, and members join, are removed and commit at once, with the gateway picking one commit. They check what DAVE refuses, frames through the decryptor's rules, and libdave's tests of displayable codes.

## How it's built

[std/crypto/dave.calx](../../std/crypto/dave.calx), in Calx, written from Discord's protocol description and libdave's C++, over [`std.crypto.mls`](crypto-mls.md) and [`std.crypto`](crypto.md)'s `AesGcm`, whose tags it cuts to 8 bytes.
