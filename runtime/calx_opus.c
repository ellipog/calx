/* Opus behind std.opus (CLX-575). The codec itself is libopus 1.5.2, in runtime/opus, which the
 * compiler builds once on its own from opus/libopus.c (toolchain.cpp). This file is the thin layer
 * std.opus calls, linked only into programs that use it.
 *
 * A decoder's or encoder's state is bytes std.opus holds, in a List<u8> of the size libopus asks
 * for, which libopus sets up in place with opus_decoder_init and opus_encoder_init. libopus keeps
 * no pointers into its own state, only offsets, so nothing needs freeing and nothing breaks if the
 * list moves. libopus's controls take a variable number of arguments, which Calx can't call, so
 * each kind has a function here. */
#include "calx_rt.h"
#include "opus/include/opus.h"

#include <string.h>

cx_usize cx_opus_dec_size(cx_i32 channels) { return (cx_usize)opus_decoder_get_size(channels); }

cx_i32 cx_opus_dec_init(cx_u8* st, cx_i32 rate, cx_i32 channels) {
    return opus_decoder_init((OpusDecoder*)st, rate, channels);
}

/* Decodes a packet, or with n 0 conceals a lost one, into out, which has room for frame_max
 * samples per channel. With fec 1 it decodes the frame before this packet from the redundancy
 * this one carries, frame_max samples of it. Gives the samples per channel, or libopus's error. */
cx_i32 cx_opus_decode(cx_u8* st, const cx_u8* data, cx_i32 n, cx_i16* out, cx_i32 frame_max, cx_i32 fec) {
    return opus_decode((OpusDecoder*)st, n == 0 ? NULL : data, n, out, frame_max, fec);
}

void cx_opus_dec_reset(cx_u8* st) { opus_decoder_ctl((OpusDecoder*)st, OPUS_RESET_STATE); }

cx_u32 cx_opus_dec_range(const cx_u8* st) {
    opus_uint32 r = 0;
    opus_decoder_ctl((OpusDecoder*)(cx_u8*)st, OPUS_GET_FINAL_RANGE(&r));
    return r;
}

/* A control that takes one int, as OPUS_SET_GAIN does. */
cx_i32 cx_opus_dec_set(cx_u8* st, cx_i32 request, cx_i32 value) {
    return opus_decoder_ctl((OpusDecoder*)st, request, (opus_int32)value);
}

/* A control that gives one int, as OPUS_GET_LAST_PACKET_DURATION does. Getting changes nothing, so
 * the state is const for std.opus, and cast back for libopus, whose controls take it either way. */
cx_i32 cx_opus_dec_get(const cx_u8* st, cx_i32 request, cx_i32* value) {
    opus_int32 v = 0;
    int r = opus_decoder_ctl((OpusDecoder*)(cx_u8*)st, request, &v);
    *value = v;
    return r;
}

cx_usize cx_opus_enc_size(cx_i32 channels) { return (cx_usize)opus_encoder_get_size(channels); }

cx_i32 cx_opus_enc_init(cx_u8* st, cx_i32 rate, cx_i32 channels, cx_i32 application) {
    return opus_encoder_init((OpusEncoder*)st, rate, channels, application);
}

/* Encodes frame samples per channel of pcm into out, which has room for cap bytes. Gives the
 * packet's length, or libopus's error. */
cx_i32 cx_opus_encode(cx_u8* st, const cx_i16* pcm, cx_i32 frame, cx_u8* out, cx_i32 cap) {
    return opus_encode((OpusEncoder*)st, pcm, frame, out, cap);
}

cx_i32 cx_opus_enc_set(cx_u8* st, cx_i32 request, cx_i32 value) {
    return opus_encoder_ctl((OpusEncoder*)st, request, (opus_int32)value);
}

cx_i32 cx_opus_enc_get(const cx_u8* st, cx_i32 request, cx_i32* value) {
    opus_int32 v = 0;
    int r = opus_encoder_ctl((OpusEncoder*)(cx_u8*)st, request, &v);
    *value = v;
    return r;
}

cx_u32 cx_opus_enc_range(const cx_u8* st) {
    opus_uint32 r = 0;
    opus_encoder_ctl((OpusEncoder*)(cx_u8*)st, OPUS_GET_FINAL_RANGE(&r));
    return r;
}

void cx_opus_enc_reset(cx_u8* st) { opus_encoder_ctl((OpusEncoder*)st, OPUS_RESET_STATE); }

/* What a packet's TOC byte and frame count say, without decoding it: its samples per channel at
 * rate, its frames, and its bandwidth. The first two give libopus's error for a packet that
 * isn't one. */
cx_i32 cx_opus_packet_samples(const cx_u8* data, cx_i32 n, cx_i32 rate) {
    return opus_packet_get_nb_samples(data, n, rate);
}

cx_i32 cx_opus_packet_frames(const cx_u8* data, cx_i32 n) { return opus_packet_get_nb_frames(data, n); }

cx_i32 cx_opus_packet_bandwidth(const cx_u8* data) { return opus_packet_get_bandwidth(data); }

/* libopus's version, "libopus 1.5.2-fixed": its length, and its bytes copied to out. */
cx_usize cx_opus_version_len(void) { return strlen(opus_get_version_string()); }

void cx_opus_version_copy(cx_u8* out) { memcpy(out, opus_get_version_string(), cx_opus_version_len()); }
