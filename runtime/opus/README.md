# libopus

These are libopus 1.5.2's files, as Xiph.Org gives them, unchanged: the C and headers of the fixed-point build that [std.opus](../../docs/std/opus.md) uses, through [calx_opus.c](../calx_opus.c). `libopus.c` is ours: it includes the rest and sets how they're built.

- From: https://downloads.xiph.org/releases/opus/opus-1.5.2.tar.gz
- SHA-256: `65c1d2f78b9f2fb20082c38cbe47c951ad5839345876e46941612ee87f9a7ce1`, as https://downloads.xiph.org/releases/opus/SHA256SUMS.txt lists it

The files are those `Makefile.am` builds without floating point, multistream, ambisonics or the DNN features (`CELT_SOURCES`, `SILK_SOURCES`, `SILK_SOURCES_FIXED`, `OPUS_SOURCES` less multistream and projection, and `OPUS_SOURCES_FLOAT`), and the headers they include. `COPYING` and `AUTHORS` are its license and authors. libopus is under the BSD license in `COPYING`, which asks that a program built with it carry its notice: a program that uses std.opus has libopus in it.

The compiler builds `libopus.c` once for each build mode, always optimized, and keeps the object in its cache. The options it builds with are in `compiler/src/toolchain.cpp`, beside SQLite's.

To update libopus, download the newest release from https://opus-codec.org/downloads/, check its SHA-256 against `SHA256SUMS.txt`, and replace these files with the new ones: the C files `libopus.c` includes, and the headers they include (`clang -MM` lists them). Then change the version and hash above and `PACKAGE_VERSION` in `libopus.c`, and run the tests and `calx run tools/opus/vectors.calx`.
