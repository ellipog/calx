/* libopus 1.5.2, as one file: the codec std.opus is built on (CLX-575), through ../calx_opus.c.
 * The files it includes are libopus's, unchanged; this file is ours. The compiler builds it once
 * for each build mode, with the options in compiler/src/toolchain.cpp, and keeps the object in its
 * cache, as it does SQLite.
 *
 * It's the fixed-point build, as configure's --enable-fixed-point makes it: every system decodes
 * a packet to the same samples, and encodes the same samples to the same packet. Only the
 * encoder's analysis of what it's given (src/analysis.c, speech or music, and how wide) uses
 * floats, and the C library's log, and that runs only at complexity 10, above the default 9. No SIMD and no run-time CPU detection: plain C, the same on x64 and Arm64, and fast
 * enough for many voices at once. Arrays a function needs are C99 variable-length arrays
 * (VAR_ARRAYS), on the stack.
 *
 * The files are those Makefile.am builds for that configuration, CELT_SOURCES, SILK_SOURCES,
 * SILK_SOURCES_FIXED, OPUS_SOURCES and OPUS_SOURCES_FLOAT, without multistream and ambisonics,
 * which std.opus doesn't use. Built as one, some files' private macros are defined once more by
 * a later file with another value: those are undefined between them. ANALYSIS_C, CELT_ENCODER_C
 * and CELT_DECODER_C, which one file each defines for its own sake, are defined first, so the
 * headers declare what those files need from the start. The decoder's output was checked to be
 * the same, sample for sample, as the files built one at a time, on RFC 8251's test vectors. */
#define ANALYSIS_C
#define CELT_ENCODER_C
#define CELT_DECODER_C
#define OPUS_BUILD 1
#define FIXED_POINT 1
#define VAR_ARRAYS 1
#define HAVE_LRINT 1
#define HAVE_LRINTF 1
/* What opus_get_version_string gives after "libopus ", as configure sets it from package_version. */
#define PACKAGE_VERSION "1.5.2"

#if defined(__arm__)
/* Without a 64-bit processor libopus multiplies in 32-bit steps that round otherwise, so its sound
 * would differ a little from every other system's. arch.h asks for LP64, and is included here with it
 * said, after the system's headers, which mean something else by it (CLX-936). */
#include <limits.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define __LP64__ 1
#include "celt/arch.h"
#undef __LP64__
#endif

#include "celt/bands.c"
#include "celt/celt.c"
#include "celt/celt_encoder.c"
#include "celt/celt_decoder.c"
#include "celt/cwrs.c"
#include "celt/entcode.c"
#include "celt/entdec.c"
#include "celt/entenc.c"
#include "celt/kiss_fft.c"
#include "celt/laplace.c"
#include "celt/mathops.c"
#include "celt/mdct.c"
#include "celt/modes.c"
#include "celt/pitch.c"
#include "celt/celt_lpc.c"
#include "celt/quant_bands.c"
#include "celt/rate.c"
#include "celt/vq.c"
#include "silk/CNG.c"
#include "silk/code_signs.c"
#include "silk/init_decoder.c"
#include "silk/decode_core.c"
#include "silk/decode_frame.c"
#include "silk/decode_parameters.c"
#include "silk/decode_indices.c"
#include "silk/decode_pulses.c"
#include "silk/decoder_set_fs.c"
#include "silk/dec_API.c"
#include "silk/enc_API.c"
#include "silk/encode_indices.c"
#include "silk/encode_pulses.c"
#include "silk/gain_quant.c"
#include "silk/interpolate.c"
#include "silk/LP_variable_cutoff.c"
#include "silk/NLSF_decode.c"
#include "silk/NSQ.c"
#include "silk/NSQ_del_dec.c"
#include "silk/PLC.c"
#include "silk/shell_coder.c"
#include "silk/tables_gain.c"
#include "silk/tables_LTP.c"
#include "silk/tables_NLSF_CB_NB_MB.c"
#include "silk/tables_NLSF_CB_WB.c"
#include "silk/tables_other.c"
#include "silk/tables_pitch_lag.c"
#include "silk/tables_pulses_per_block.c"
#include "silk/VAD.c"
#include "silk/control_audio_bandwidth.c"
#include "silk/quant_LTP_gains.c"
#include "silk/VQ_WMat_EC.c"
#include "silk/HP_variable_cutoff.c"
#include "silk/NLSF_encode.c"
#include "silk/NLSF_VQ.c"
#include "silk/NLSF_unpack.c"
#include "silk/NLSF_del_dec_quant.c"
#include "silk/process_NLSFs.c"
#include "silk/stereo_LR_to_MS.c"
#include "silk/stereo_MS_to_LR.c"
#include "silk/check_control_input.c"
#include "silk/control_SNR.c"
#include "silk/init_encoder.c"
#include "silk/control_codec.c"
#include "silk/A2NLSF.c"
#include "silk/ana_filt_bank_1.c"
#include "silk/biquad_alt.c"
#include "silk/bwexpander_32.c"
#include "silk/bwexpander.c"
#include "silk/debug.c"
#include "silk/decode_pitch.c"
#include "silk/inner_prod_aligned.c"
#include "silk/lin2log.c"
#include "silk/log2lin.c"
#include "silk/LPC_analysis_filter.c"
#include "silk/LPC_inv_pred_gain.c"
#include "silk/table_LSF_cos.c"
#undef QA
#include "silk/NLSF2A.c"
#include "silk/NLSF_stabilize.c"
#include "silk/NLSF_VQ_weights_laroia.c"
#include "silk/pitch_est_tables.c"
#include "silk/resampler.c"
#include "silk/resampler_down2_3.c"
#include "silk/resampler_down2.c"
#include "silk/resampler_private_AR2.c"
#include "silk/resampler_private_down_FIR.c"
#include "silk/resampler_private_IIR_FIR.c"
#include "silk/resampler_private_up2_HQ.c"
#include "silk/resampler_rom.c"
#include "silk/sigm_Q15.c"
#include "silk/sort.c"
#include "silk/sum_sqr_shift.c"
#include "silk/stereo_decode_pred.c"
#include "silk/stereo_encode_pred.c"
#include "silk/stereo_find_predictor.c"
#include "silk/stereo_quant_pred.c"
#include "silk/LPC_fit.c"
#include "silk/fixed/LTP_analysis_filter_FIX.c"
#include "silk/fixed/LTP_scale_ctrl_FIX.c"
#include "silk/fixed/corrMatrix_FIX.c"
#include "silk/fixed/encode_frame_FIX.c"
#include "silk/fixed/find_LPC_FIX.c"
#include "silk/fixed/find_LTP_FIX.c"
#include "silk/fixed/find_pitch_lags_FIX.c"
#include "silk/fixed/find_pred_coefs_FIX.c"
#include "silk/fixed/noise_shape_analysis_FIX.c"
#include "silk/fixed/process_gains_FIX.c"
#include "silk/fixed/regularize_correlations_FIX.c"
#include "silk/fixed/residual_energy16_FIX.c"
#include "silk/fixed/residual_energy_FIX.c"
#include "silk/fixed/warped_autocorrelation_FIX.c"
#include "silk/fixed/apply_sine_window_FIX.c"
#include "silk/fixed/autocorr_FIX.c"
#undef QA
#include "silk/fixed/burg_modified_FIX.c"
#include "silk/fixed/k2a_FIX.c"
#include "silk/fixed/k2a_Q16_FIX.c"
#include "silk/fixed/pitch_analysis_core_FIX.c"
#include "silk/fixed/vector_ops_FIX.c"
#include "silk/fixed/schur64_FIX.c"
#include "silk/fixed/schur_FIX.c"
#include "src/opus.c"
#include "src/opus_decoder.c"
#include "src/opus_encoder.c"
#include "src/extensions.c"
#include "src/repacketizer.c"
#include "src/analysis.c"
#include "src/mlp.c"
#include "src/mlp_data.c"
