---
title: std.crypto.pkcs12
description: PKCS #12 files (.p12 and .pfx) read with their password, as Java's keystore and Python's cryptography read them, each private key with its certificate chain.
---

# `std.crypto.pkcs12`

A PKCS #12 file, `.p12` or `.pfx`, keeps private keys and certificates under a password: a client certificate that signs in to a service, or a server's TLS key. `read_pkcs12` checks the file's MAC with the password, decrypts what's encrypted in it, and gives each private key as a PKCS#8 PrivateKeyInfo in DER, which [`std.crypto`](crypto.md)'s `P256Key.from_der` and `RsaKey.from_der` read, with its certificate chain. It reads what Java's `KeyStore.getInstance("PKCS12").load(stream, password)` and Python's `cryptography` `pkcs12.load_pkcs12(data, password)` read.

```calx
import std.crypto.pkcs12.{read_pkcs12}
import std.fs.{read}

// The one private key in a .p12 file, with its certificate chain, as a client certificate has
// them.
fn client_key(path: String, password: String) -> (List<u8>, List<List<u8>>) ! String {
    let bytes = match read(path) {
        ok(b) => b,
        err(e) => fail "can't read {path}: {e}",
    }
    let p12 = match read_pkcs12(bytes, password) {
        ok(p) => p,
        err(e) => fail "{path}: {e}",
    }
    if p12.keys.len() != 1 {
        fail "{path} has {p12.keys.len()} private keys"
    }
    return (p12.keys[0].der.copy(), p12.keys[0].chain.copy())
}

fn main() {
    match client_key("client.p12", "secret") {
        ok((key, chain)) => println("a key of {key.len()} bytes, and {chain.len()} certificates"),
        err(_) => println("no client.p12 here"),    // out: no client.p12 here
    }
    match read_pkcs12([0x30, 0x03, 0x02, 0x01, 0x03], String("secret")) {
        ok(_) => println("read"),
        err(e) => println("{e}"),    // out: not a PKCS #12 file as RFC 7292 has it: the PFX has 1 parts
    }
}
```

| Item | Gives |
| --- | --- |
| `read_pkcs12(bytes: List<u8>, password: String) -> Pkcs12 ! Pkcs12Error` | The keys and certificates in the file, decrypted with the password. An empty password is tried as two zero bytes, then as none, as Java tries `""` and then `"\0"`. Bytes after the file are ignored, as Java ignores them |
| `p.keys -> List<Pkcs12Key>` | The private keys, in the file's order |
| `p.certificates -> List<Pkcs12Certificate>` | Every certificate, in the file's order, the keys' own among them |
| `k.der -> List<u8>` | The key, a PKCS#8 PrivateKeyInfo in DER |
| `k.name -> String?` | Its `friendlyName`, which Java takes as its alias |
| `k.key_id -> List<u8>?` | Its `localKeyId`, which ties it to its certificate |
| `k.chain -> List<List<u8>>` | Its certificate chain in DER, its own certificate first and then each one's issuer, as Java's `getCertificateChain` gives it ([below](#chains)). Empty if no certificate is the key's |
| `c.der`, `c.name`, `c.key_id` | A certificate in DER, and its `friendlyName` and `localKeyId` |

| `Pkcs12Error` | When |
| --- | --- |
| `Malformed(String)` | It isn't PKCS #12, or something in it isn't as RFC 7292 has it, which the text says |
| `WrongPassword` | The MAC doesn't check out with the password, or, in a file with no MAC, something encrypted doesn't decrypt with it |
| `Unsupported(String)` | It's PKCS #12, with something this doesn't read: version 1 or 2, public-key integrity or privacy (`signedData`, `envelopedData`), another cipher, KDF or hash, which the text names, or more than 5,000,000 iterations, Java's limit |

A `Pkcs12Error` shows as text, such as `the password is wrong`.

## What it reads

| Part | Read |
| --- | --- |
| The MAC | HMAC with SHA-1, SHA-256, SHA-384, SHA-512 or MD5 over PKCS #12's own key derivation (RFC 7292 appendix B), and RFC 9579's PBMAC1 over PBKDF2. A file with no MAC is read unchecked |
| Newer encryption | PBES2 (RFC 8018): PBKDF2 with HMAC-SHA-1, -SHA-256, -SHA-384 or -SHA-512, and AES-128, -192 or -256 or triple DES, in CBC mode. OpenSSL 3 and 4, Java's `keytool` and Windows write AES-256 |
| Older encryption | PKCS #12's own schemes with SHA-1: triple DES with 3 keys or 2, RC2 with 128 or 40 bits, and RC4 with 128 or 40. Older OpenSSL wrote triple DES for keys and 40-bit RC2 for certificates, and Windows triple DES |
| Bags | Shrouded keys and plain ones, X.509 certificate bags, and SafeContents inside a bag. CRLs, secrets and other certificates are skipped |
| Encoding | BER, as PKCS #12 is: indefinite lengths and strings in pieces, as Windows and Java have written them |

## Chains

Each key's chain is built as Java's keystore builds it:

1. The key's certificate is the one with its `localKeyId` and `friendlyName`, else the last with its `localKeyId`, else the last with its `friendlyName`, ignoring case.
2. A file with no `localKeyId`s, as some tools write, has Java's stand-ins: `01` for the first key, and for a certificate first in its SafeContents once there's one key.
3. Each certificate's issuer is the first certificate whose subject is its issuer and whose subject key identifier is its authority key identifier, or else the last whose subject is its issuer and that has none.
4. It ends at a certificate that is its own issuer, one with no issuer in the file, or one already in the chain.

Where this differs from Java 25:

- Names are compared as their DER, where Java's `X500Principal.equals` compares them case-blind and with spaces folded. Certificates from one authority encode its name the same, so that only matters for a chain whose names were written by different tools.
- A certificate is its own issuer if its subject and issuer are the same name, where Java also checks its signature with its own key.
- Java drops a second key that has no `localKeyId`, and keeps one of two keys with the same `friendlyName`; both are here.
- Java 25 reads neither plain key bags, PBMAC1, PBES2 with triple DES, nor 2-key triple DES, which are read here.

## Checked against Java

- OpenSSL 4.1 wrote a client's 2048-bit RSA key and certificate, with an intermediate's and a root's, as PBES2 with AES-256 and a SHA-256 MAC, its default, with PBMAC1, with PBES2 triple DES and a SHA-512 MAC, and with the legacy schemes: triple DES, 40- and 128-bit RC2, 40- and 128-bit RC4 and 2-key triple DES. Java 25's `keytool` copied the first into its own. Others have an empty password, no MAC, and a P-256 key under a password that isn't ASCII.
- For every file Java's `KeyStore.load` reads, `read_pkcs12` gives the key bytes Java's `getKey(alias, password).getEncoded()` gives, and the chain `getCertificateChain` gives, in its order. A wrong password is `WrongPassword` where Java throws `keystore password was incorrect` ([tests](../../tests/std/pkcs12.calx)).

## How it's built

[std/crypto/pkcs12.calx](../../std/crypto/pkcs12.calx), in Calx, written from RFC 7292 (PKCS #12), RFC 8018 (PBES2 and PBKDF2), RFC 9579 (PBMAC1), FIPS 197 (AES), FIPS 46-3 (DES) and RFC 2268 (RC2). Its ciphers only decrypt, and go by table and by bit, so their time depends on the key and the data. That's no matter for a file read once at start, and it makes them unfit for a secret an attacker can time again and again. PBKDF2 is [`std.hash`](hash.md)'s `pbkdf2_hmac`, and the HMACs and hashes are `std.hash`'s, in the runtime.
