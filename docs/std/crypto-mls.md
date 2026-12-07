---
title: std.crypto.mls
description: Messaging Layer Security (RFC 9420), the group key agreement Discord's DAVE voice encryption is built on - key packages, joining from a Welcome, proposals and commits that add, update and remove members, the ratchet tree, private messages, and secrets exported from each epoch, in cipher suites 1, 2 and 3.
---

# `std.crypto.mls`

MLS gives a group of clients a secret for each epoch that only the group's members know. The server that carries their messages, the delivery service, can't read them. A member adds, removes or replaces members with a Commit, which starts the next epoch. Members who leave can't read later epochs, and new members can't read earlier ones. Each epoch's secrets come from a ratchet tree of HPKE keys, one leaf per member, so a Commit is encrypted to a few subtrees rather than to every member one by one.

A client makes a key package and gives it to whoever adds it. It joins from the Welcome that the adding Commit comes with, processes the group's Proposals and Commits, makes Commits of its own, and exports secrets from each epoch. Discord's DAVE voice encryption runs this way: the voice gateway is the delivery service and an external sender, and each member's media keys are exported from the group.

```calx
import std.crypto.mls.{CipherSuite, Credential, Group, KeyPackageBundle, SignatureKey}

fn main() {
    let suite = CipherSuite.P256Aes128GcmP256

    // Alice makes a group of one, and Bob a key package, which he sends her.
    let alice_kp = KeyPackageBundle.new(SignatureKey.generate(suite), Credential.basic("alice".to_bytes()))
    var alice = Group.create("room 7".to_bytes(), alice_kp)
    let bob_kp = KeyPackageBundle.new(SignatureKey.generate(suite), Credential.basic("bob".to_bytes()))

    // Alice commits an Add of Bob. The Welcome goes to Bob, and the Commit to the group.
    let added = alice.commit(adds: [bob_kp.key_package()])!
    var bob = Group.join(added.welcome.copy(), bob_kp)!
    alice = added.group
    println("{alice.epoch()} {bob.epoch()} {bob.members().len()}")    // out: 1 1 2

    // Both have the same secrets.
    println("{alice.export_secret("app key", [], 16) == bob.export_secret("app key", [], 16)}")    // out: true

    // Application data, sealed by one and opened by the other.
    let sealed = alice.encrypt("hello".to_bytes())!
    match bob.process(sealed)! {
        Application { sender, data, authenticated_data: _ } => println("{sender}: {String.from_utf8(data) ?? String()}"),    // out: 0: hello
        _ => println("something else"),
    }
}
```

A group can let an external sender propose. DAVE's voice gateway proposes adding and removing members, and a member commits what it proposed:

```calx
import std.crypto.mls.{CipherSuite, Credential, ExternalSender, Group, KeyPackageBundle, SignatureKey, external_add, external_senders_extension}

fn main() {
    let suite = CipherSuite.P256Aes128GcmP256
    let gateway = SignatureKey.generate(suite)
    let entry = ExternalSender { signature_key: gateway.public_key(), credential: Credential.basic("gateway".to_bytes()) }

    let alice_kp = KeyPackageBundle.new(SignatureKey.generate(suite), Credential.basic("alice".to_bytes()))
    var alice = Group.create("call".to_bytes(), alice_kp, [external_senders_extension([entry])])

    // The gateway proposes adding Bob, and Alice caches the proposal.
    let bob_kp = KeyPackageBundle.new(SignatureKey.generate(suite), Credential.basic("bob".to_bytes()))
    let proposal = external_add(gateway, 0, alice.group_id(), alice.epoch(), bob_kp.key_package())!
    match alice.process(proposal)! {
        Proposal { reference, sender, kind: _ } => println("{reference.len()} {sender}"),    // out: 32 External(0)
        _ => println("something else"),
    }

    // Her commit covers it by reference.
    let commit = alice.commit()!
    let bob = Group.join(commit.welcome.copy(), bob_kp)!
    println("{commit.group.epoch_authenticator() == bob.epoch_authenticator()}")    // out: true
}
```

## Groups

| Item | Gives |
| --- | --- |
| `Group.create(group_id: List<u8>, bundle: KeyPackageBundle, extensions: List<Extension> = []) -> Group` | A new group of one member, the bundle's, in epoch 0, with these extensions, such as `external_senders_extension`. The bundle's key package can still join another group |
| `Group.join(welcome: List<u8>, bundle: KeyPackageBundle, ratchet_tree: List<u8> = [], psks: List<(List<u8>, List<u8>)> = []) -> Group ! MlsError` | The group a Welcome adds the bundle's key package to. The Welcome can be bare, as DAVE sends it, or an MLSMessage. The tree comes from the Welcome's ratchet_tree extension, or from `ratchet_tree` if it has none. `psks` are the external pre-shared keys, id and secret, that the Welcome may name. Everything is checked: the GroupInfo's signature, the tree's hash, its parent hashes and every leaf, the keys a path secret gives, and the confirmation tag |
| `g.process(message: List<u8>) -> Received ! MlsError` | Takes a Proposal, Commit or application message for the group, an MLSMessage, public or private. A proposal is checked and cached for a commit to cover, and a commit is checked and applied, which moves the group to its epoch. If either fails, the group is as it was |
| `g.commit(adds: List<List<u8>> = [], removes: List<u32> = [], force_path: bool = false, inline_tree: bool = true, private: bool = false) -> CommitOutput ! MlsError` | A Commit of every cached proposal, by reference, and of Adds of the key packages in `adds` and Removes of the leaves in `removes`, inline. It has an UpdatePath when a proposal needs one, when there are no proposals, or with `force_path`. The Welcome holds the ratchet tree unless `inline_tree` is false. The Commit is a PublicMessage, as DAVE wants, unless `private` is true. The group itself doesn't change |
| `g.propose_add(key_package: List<u8>) -> List<u8> ! MlsError`, `g.propose_remove(index: u32) -> List<u8> ! MlsError` | A proposal signed by this member, as a PublicMessage, and cached here too |
| `g.encrypt(data: List<u8>, authenticated_data: List<u8> = [], padding: usize = 0) -> List<u8> ! MlsError` | Application data sealed for the group as a PrivateMessage, with the next key of this member's ratchet, padded with `padding` zero bytes. Fails while proposals are cached, since they must be committed first |
| `g.export_secret(label: String, context: List<u8>, len: usize) -> List<u8>` | MLS-Exporter: `len` bytes for `label` and `context` from this epoch, the same for every member |
| `g.epoch_authenticator() -> List<u8>` | The same for every member in this epoch, for comparing out of band. DAVE shows it as a code of 30 digits |
| `g.epoch() -> u64`, `g.group_id() -> List<u8>`, `g.suite() -> CipherSuite`, `g.own_index() -> u32` | The epoch, from 0, the group's ID, its cipher suite, and this member's leaf |
| `g.members() -> List<Member>`, `g.member(index: u32) -> Member?` | The members, in order of their leaves, or the one at a leaf |
| `g.extensions() -> List<Extension>`, `g.external_senders() -> List<ExternalSender>` | The group context's extensions, and the senders its external_senders extension names |
| `g.ratchet_tree() -> List<u8>`, `g.tree_hash() -> List<u8>` | The ratchet tree as a ratchet_tree extension holds it, which a joiner whose Welcome has none needs, and its hash |
| `g.group_info(inline_tree: bool = true) -> List<u8>` | A GroupInfo for this epoch as an MLSMessage, signed by this member |
| `g.pending_proposals() -> List<List<u8>>`, `g.forget_proposal(reference: List<u8>) -> bool`, `g.forget_proposals()` | The ProposalRefs of the cached proposals, and forgetting one, as DAVE's gateway revokes them, or all |
| `g.add_psk(id: List<u8>, secret: List<u8>)` | An external pre-shared key that commits can name |
| `g.is_active() -> bool` | `false` once a commit has removed this member |

| `CommitOutput` | Holds |
| --- | --- |
| `message: List<u8>` | The Commit, as an MLSMessage, for the group |
| `welcome: List<u8>` | The Welcome, bare, for the members it adds, or empty |
| `group: Group` | The group in the commit's epoch. A member can't process its own commit, so when the delivery service accepts it, this is the group to go on with |

| `Received` | When |
| --- | --- |
| `Proposal { reference: List<u8>, sender: MlsSender, kind: ProposalKind }` | A proposal, now cached, with the ProposalRef a commit covers it by |
| `Commit(CommitInfo)` | A commit, now applied |
| `Application { sender: u32, data: List<u8>, authenticated_data: List<u8> }` | Application data from the member at leaf `sender` |

A `CommitInfo` has the committer's leaf `sender`, the `epoch` it began, the `references` it covered and the `proposals` it applied, each a `ProposalKind`, how many came `inline`, the leaves `added` and `removed`, whether it had a `path`, and whether it `removed_me`. A `ProposalKind` is `Add { key_package, credential, signature_key }`, `Update(index)`, `Remove(index)`, `PreSharedKey`, `ReInit`, `ExternalInit` or `GroupContextExtensions`. An `MlsSender` is `Member(index)`, `External(index)`, `NewMemberProposal` or `NewMemberCommit`. A `Member` has its leaf `index`, `credential`, `signature_key` and `encryption_key`.

## Key packages and keys

| Item | Gives |
| --- | --- |
| `KeyPackageBundle.new(signer: SignatureKey, credential: Credential, not_before: u64 = 0, not_after: u64 = u64.MAX, credential_types: List<u16> = [], extension_types: List<u16> = [], proposal_types: List<u16> = [], leaf_extensions: List<Extension> = [], extensions: List<Extension> = []) -> KeyPackageBundle` | A new key package for the signer's suite, with new init and encryption keys. Its lifetime covers every moment unless one is given, as DAVE wants. Its capabilities list version 1, the suite, the credential's type and `credential_types`, and the non-default extension and proposal types the client supports |
| `KeyPackageBundle.from_parts(key_package: List<u8>, init_key: List<u8>, encryption_key: List<u8>, signer: SignatureKey) -> KeyPackageBundle ! MlsError` | The bundle for a key package made elsewhere, from its private keys |
| `b.key_package() -> List<u8>`, `b.message() -> List<u8>` | The KeyPackage, bare, as DAVE's gateway takes it, or as an MLSMessage |
| `b.reference() -> List<u8>`, `b.suite() -> CipherSuite`, `b.encryption_key() -> List<u8>` | Its KeyPackageRef, its suite, and its leaf's public encryption key |
| `SignatureKey.generate(suite: CipherSuite) -> SignatureKey` | A new signature key: ECDSA on P-256 for suite 2, Ed25519 for 1 and 3 |
| `SignatureKey.from_bytes(suite: CipherSuite, bytes: List<u8>) -> SignatureKey?` | The key in its 32 bytes, P-256's number or Ed25519's seed |
| `k.bytes() -> List<u8>`, `k.public_key() -> List<u8>`, `k.suite() -> CipherSuite` | The private key's bytes, the public key as a leaf holds it, 65 bytes uncompressed for P-256 or 32 for Ed25519, and its suite |
| `Credential.basic(identity: List<u8>) -> Credential`, `Credential.x509(certificates: List<List<u8>>) -> Credential` | A basic credential, as DAVE's are, its identity a user ID in 8 bytes, or an X.509 one, which nothing here checks |
| `c.kind`, `c.identity`, `c.certificates` | Its type, 1 or 2, and what it holds |
| `Extension { kind: u16, data: List<u8> }` | An extension, its type and bytes |
| `ExternalSender { signature_key: List<u8>, credential: Credential }`, `ExternalSender.from_bytes(bytes: List<u8>) -> ExternalSender ! MlsError`, `s.bytes() -> List<u8>` | A sender the group lets propose from outside, read from and written to its encoding, which DAVE's gateway sends |
| `external_senders_extension(senders: List<ExternalSender>) -> Extension` | The group extension that names them |
| `external_add(signer: SignatureKey, sender_index: u32, group_id: List<u8>, epoch: u64, key_package: List<u8>) -> List<u8> ! MlsError`, `external_remove(signer, sender_index, group_id, epoch, removed: u32) -> List<u8>` | An Add or Remove proposal from an external sender, as DAVE's gateway makes them |
| `proposal_reference(suite: CipherSuite, message: List<u8>) -> List<u8> ! MlsError` | The ProposalRef of a proposal in a PublicMessage |
| `split_messages(bytes: List<u8>) -> List<List<u8>> ! MlsError`, `split_first_message(bytes: List<u8>) -> (List<u8>, List<u8>) ! MlsError` | MLSMessages one after another, each as its own bytes, as DAVE's proposals opcode lists them, or the first and what follows it, as its commit opcode puts a bare Welcome after the commit |

## Cipher suites

| `CipherSuite` | Number | HPKE | AEAD | Signatures |
| --- | --- | --- | --- | --- |
| `X25519Aes128GcmEd25519` | 1 | DHKEM(X25519) | AES-128-GCM | Ed25519 |
| `P256Aes128GcmP256` | 2 | DHKEM(P-256) | AES-128-GCM | ECDSA on P-256 |
| `X25519ChaCha20Poly1305Ed25519` | 3 | DHKEM(X25519) | ChaCha20-Poly1305 | Ed25519 |

All three hash with SHA-256. A suite also has the RFC's labeled functions, which extensions such as DAVE's self-signature use: `s.expand_with_label(secret, label, context, len)`, `s.derive_secret(secret, label)`, `s.derive_tree_secret(secret, label, generation, len)`, `s.ref_hash(label, value)`, `s.sign_with_label(key, label, content)`, `s.verify_with_label(public, label, content, signature)`, `s.encrypt_with_label(public, label, context, plaintext)` and `s.decrypt_with_label(private, label, context, kem_output, ciphertext)`, with `s.hash`, `s.mac`, `s.extract`, `s.hpke()`, `s.hash_len()`, `s.key_len()` and `s.id()`.

| `MlsError` | When |
| --- | --- |
| `Malformed(String)` | The bytes aren't what RFC 9420 encodes, which the text says |
| `Invalid(String)` | It reads, but breaks one of the RFC's rules or doesn't check out: a signature, a tag, a key, an epoch |
| `Unsupported(String)` | It's MLS, but uses what this doesn't do: another version or suite, an external commit, a ReInit, or a pre-shared key it doesn't have |

An `MlsError` shows as text, such as `invalid MLS: a message for epoch 3, not 5`.

- Safe Calx can't read the clock, so a leaf's lifetime isn't checked against the time. DAVE's are always every moment, and its members don't check them either.
- A member can't process a Commit it made: when the delivery service accepts it, the member goes on with `CommitOutput.group`. DAVE's gateway sends the winning Commit back to every member, and a member whose Commit won recognizes it by its bytes.
- A PrivateMessage's keys come from its sender's ratchet. A message can be up to 1024 generations ahead, and the keys of the 128 most recent generations it skipped are kept for messages that come late. A key is deleted once it's used, so a message opens once.
- There are no external commits, no ReInit and no branching, and no suites 4 to 7, which need X448, P-384 or P-521.
- The [tests](../../tests/std/mls.calx) hold the mlswg test vectors' crypto-basics for suites 1 to 3, and 34 passive-client scenarios. Each joins a group from its Welcome and follows the commits of each epoch: every scenario of suite 2, and three from each file for suites 1 and 3. All 64 scenarios of the three suites, every epoch of the 200 in the random one, and every other vector file for these suites passed in a wider check: tree math, key schedule, PSKs, secret tree, message protection, transcript hashes, Welcome, tree validation, tree operations, TreeKEM, and the encoding of all 300 messages. [Those of groups](../../tests/std/mls_group.calx) run a group in each suite through external proposals, commits with and without paths, Welcomes with and without the tree, member proposals, private messages and what's refused.

## How it's built

[std/crypto/mls.calx](../../std/crypto/mls.calx), in Calx, written from RFC 9420. HPKE is [`std.crypto.hpke`](crypto-hpke.md), the signatures, AEADs and key exchanges are [`std.crypto`](crypto.md)'s, and HKDF and HMAC are [`std.hash`](hash.md)'s.

| Part | How |
| --- | --- |
| The ratchet tree | An array of optional nodes, leaf i at 2i, with the RFC's Appendix C index arithmetic. A tree from a Welcome is padded with blank nodes to full width |
| Tree and parent hashes | Worked out from the encoded nodes as they're needed. Parent hashes are checked top down, as RFC 9420 7.9.2 allows: each non-blank parent must have exactly one descendant whose parent hash, resolution and unmerged leaves fit it |
| TreeKEM | A committer's path secrets come from a random leaf secret, and each is sealed to the resolution of its node's child off the path, with new members left out. A receiver decrypts at its common ancestor with the committer and derives the rest, checking each public key |
| Secrets | The key schedule, the secret tree and the transcript hashes, as RFC 9420 8 and 9 have them. A sender's ratchets start when its first message comes |
| A commit | Applied to a copy of the group, which replaces it only once everything has checked out |

On an i9-13900K in WSL, in a release build, in suite 2: joining a group of 50 takes 18 ms, which checks every leaf's signature and the whole tree. A commit that removes a member, with an UpdatePath, takes 18 ms to make and about 1.3 ms for each member to process.
