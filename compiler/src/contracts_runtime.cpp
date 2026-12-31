// What each of the runtime's functions can do, for contracts.cpp. A contract holds only as far as this
// table is right, so a function that isn't in it is refused, and tests/contracts/runtime_table.calx
// fails when calx_rt.h has one that's missing here, or its C does more than its row says.
#include "contracts.h"

namespace calx {

// `does` has a letter for each: `a` allocates, `f` gives memory back, `l` takes a lock, `w` waits, `s`
// spins, `p` can panic, `y` asks the system for something, `c` copies a buffer, `t` uses the terminal,
// `F` files, `N` the network, `P` processes, `E` the environment, `G` what the whole program shares,
// `T` threads or queues, `C` a clock, `R` the system's random numbers, and `X` runs code that isn't in
// the program. What's about files, the network and the like has all it could do, rather than each
// function's own.
const std::vector<RuntimeRow>& runtime_rows() {
    static const std::vector<RuntimeRow> rows = {
        {"",
         "cx_sync_in_loop cx_sync_here cx_sync_event_object cx_sync_event_share cx_sync_events_most "
         "cx_sync_lock_share cx_sync_lock_node cx_sync_order_checked cx_sync_order_why cx_sync_order_given "
         "cx_env_os cx_env_arch cx_panic_caught cx_panic_caught_len cx_fuel_set cx_fuel_left cx_arena_used "
         "cx_str_contains cx_utf8_valid cx_bytes_below cx_str_java_hash cx_str_java_hash_fast cx_str_utf16_len cx_parse_i64 "
         "cx_parse_u64 cx_parse_i64_radix cx_parse_u64_radix cx_parse_float_wq cx_parse_float_rest cx_fmt_begin "
         "cx_fmt_end cx_str_find cx_str_find_last cx_bytes_find cx_bytes_rare cx_bytes_find_rare cx_rx_skip cx_copy "
         "cx_copy_bytes "
         "cx_rx_find_grams cx_rx_find_sets cx_rx_sets_fast cx_bytes_find3 cx_bytes_find5 cx_bytes_find_break "
         "cx_bytes_skip_starters cx_csv_count_rows cx_csv_scalar cx_csv_finish cx_text_trim "
         "cx_text_words_next cx_digest_start cx_digest_add cx_digest_finish cx_digest_hmac_sha256 "
         "cx_digest_blake2b_start cx_digest_blake2b_add cx_digest_blake2b_finish cx_digest_blake2s_start "
         "cx_digest_blake2s_add cx_digest_blake2s_finish cx_ed25519_public cx_ed25519_sign cx_ed25519_check "
         "cx_ed25519_verify cx_x25519 cx_x25519_public cx_p256_scalar_check cx_p256_public cx_p256_check "
         "cx_p256_decompress cx_p256_sign cx_p256_verify cx_p256_ecdh cx_aead_chacha_seal cx_aead_chacha_open "
         "cx_gcm_start cx_gcm_seal cx_gcm_open cx_gcm_open_short cx_cfb8_start cx_cfb8_encrypt cx_cfb8_decrypt "
         "cx_cfb8_state cx_zlib_adler32 cx_inflate_len cx_inflate_used "
         "cx_deflate_bound cx_lz4_xxh32 cx_lz4_bound cx_lz4_compress cx_lz4_compress_block cx_lz4_decode_block "
         "cx_jpg_divisors cx_jpg_fdct2 cx_jpg_fdct1 "
         "cx_jpg_ycc cx_jpg_down22 cx_jpg_down21 cx_jpg_huff cx_jpg_huff_end cx_jpg_pack cx_xz_lzma2_size "
         "cx_xz_lzma2_start cx_xz_lzma2 cx_xz_lzma1_start cx_xz_lzma1 cx_xz_len cx_xz_used cx_xz_delta cx_xz_bcj "
         "cx_xz_crc64 cx_xz_resume cx_xz_slide cx_xz_chain_start cx_xz_chain cx_xze_blocks cx_xze_take "
         "cx_bz2_ctx_size cx_bz2_init cx_bz2_start cx_bz2_used cx_bz2e_size cx_zstd_ctx_size cx_zstd_ent_size "
         "cx_zstd_init cx_zstd_dict cx_zstd_frame cx_zstd_xxh64 cx_zstd_dict_params_size cx_zstd_dict_params "
         "cx_zstd_block cx_zstd_block_end cx_zstd_xxh_size cx_zstd_xxh_start cx_zstd_xxh_add cx_zstd_xxh_end "
         "cx_zse_bound cx_zse_dict_key cx_opus_dec_size cx_opus_dec_init cx_opus_decode cx_opus_dec_reset "
         "cx_opus_dec_range cx_opus_dec_set cx_opus_dec_get cx_opus_enc_size cx_opus_enc_init cx_opus_encode "
         "cx_opus_enc_set cx_opus_enc_get cx_opus_enc_range cx_opus_enc_reset cx_opus_packet_samples "
         "cx_opus_packet_frames cx_opus_packet_bandwidth cx_opus_version_len cx_opus_version_copy cx_fs_separator "
         "cx_panic_push cx_panic_pop cx_panic_context_count cx_panic_context_more cx_panic_context_text "
         "cx_panic_context_text_len cx_panic_context_values cx_panic_context_value cx_panic_got cx_panic_got_len "
         "cx_hash_bytes cx_jt_size_for cx_jt_tree_put cx_jt_tree_remove cx_jt_clear cx_jt_order_drop "
         "cx_jt_str_order cx_oh_max_fill cx_oh_trim_size cx_caller_str cx_string_lit cx_sv cx_str_cmp cx_str_view "
         "cx_skey_short cx_skey_probe cx_str_eq cx_skey_eq cx_skey_str cx_skey_view cx_string_clear cx_utf8_next "
         "cx_utf16_next cx_read8 cx_eight_digits cx_eight_value cx_parse_float cx_parse_f64 cx_parse_f32 "
         "cx_str_starts_with cx_str_ends_with cx_utf8_starts_at cx_u64_text cx_text_trim_prefix "
         "cx_text_trim_suffix cx_hash_mix cx_hash_word cx_hash_str cx_find2 cx_text_find cx_reverse16 "
         "cx_reverse_elems cx_text_split_next cx_text_lines_next cx_group_match cx_group_free cx_group_empty "
         "cx_group_full cx_table_tag cx_table_capacity cx_table_set cx_table_free_slot cx_table_erase "
         "cx_table_grown cx_lk_bytes cx_lk_links cx_lk_end cx_lk_unlink cx_lk_push_back cx_lk_push_front "
         "cx_lk_move cx_handle_key cx_div_wide_u64 cx_jt_spread cx_jt_first cx_java_long_hash cx_java_float_hash "
         "cx_java_double_hash cx_jt_release cx_oh_mix32 cx_oh_mix64 cx_oh_tag cx_oh_ready cx_f64_to_i32 "
         "cx_f64_to_i64 cx_f32_to_i32 cx_f32_to_i64 cx_round_f64 cx_round_f32 cx_abs_f32 cx_abs_f64 "
         "cx_u64_to_f32 cx_i64_to_f32 "
         "cx_simd_movemask_f32x4 cx_simd_movemask_f32x8 cx_simd_movemask_f64x2 cx_simd_movemask_f64x4 "
         "cx_simd_movemask_i32x4 cx_simd_movemask_u32x4 cx_simd_movemask_i32x8 cx_simd_movemask_u32x8 "
         "cx_simd_movemask_i64x2 cx_simd_movemask_u64x2 cx_simd_movemask_i64x4 cx_simd_movemask_u64x4 "
         "cx_simd_movemask_i8x16 cx_simd_movemask_u8x16 cx_simd_movemask_i8x32 cx_simd_movemask_u8x32 "
         "cx_simd_movemask_i16x8 cx_simd_movemask_u16x8 cx_simd_movemask_i16x16 cx_simd_movemask_u16x16 "
         "cx_simd_madd_i16x8 cx_simd_madd_i16x16 cx_simd_permute_f32x8 cx_simd_permute_i32x8 "
         "cx_simd_permute_u32x8 cx_simd_load_u8_i32x8 cx_simd_load_u8_i32x4 cx_simd_from_u64_bytes_i32x8 "
         "cx_simd_from_u32_bytes_i32x4 cx_simd_load_u8_i16x16 cx_simd_load_u8_i16x8 CX_VIEW CX_ANY CX_CRIT_ENTER "
         "CX_CRIT_LEAVE CX_SLOT CX_JT_HASH CX_JT_NEXT CX_FLOOR CX_INT_MINMAX CX_INT_ABS CX_FLOAT_MINMAX "
         "CX_TOTAL_CMP CX_SIMD_MEM CX_SIMD_FLOAT_MINMAX cx_probe_read cx_signal_pc cx_build_id cx_build_info "
         "memcpy memmove memset memcmp strlen cx_fuel_disarm cx_fuel_restore cx_f64_to_i32_clamp "
         "cx_f64_to_i64_clamp cx_f32_to_i32_clamp cx_f32_to_i64_clamp cx_min_i8 cx_max_i8 cx_min_i16 cx_max_i16 "
         "cx_min_i32 cx_max_i32 cx_min_i64 cx_max_i64 cx_min_u8 cx_max_u8 cx_min_u16 cx_max_u16 cx_min_u32 "
         "cx_max_u32 cx_min_u64 cx_max_u64 cx_min_usize cx_max_usize cx_abs_i8 cx_abs_i16 cx_abs_i32 cx_abs_i64 "
         "cx_min_f32 cx_max_f32 cx_min_f64 cx_max_f64 cx_total_cmp_f32 cx_total_cmp_f64 cx_simd_load_f32x4 "
         "cx_simd_store_f32x4 cx_simd_load_f32x8 cx_simd_store_f32x8 cx_simd_load_f64x2 cx_simd_store_f64x2 "
         "cx_simd_load_f64x4 cx_simd_store_f64x4 cx_simd_load_i32x4 cx_simd_store_i32x4 cx_simd_load_i32x8 "
         "cx_simd_store_i32x8 cx_simd_load_u32x4 cx_simd_store_u32x4 cx_simd_load_u32x8 cx_simd_store_u32x8 "
         "cx_simd_load_i64x2 cx_simd_store_i64x2 cx_simd_load_i64x4 cx_simd_store_i64x4 cx_simd_load_u64x2 "
         "cx_simd_store_u64x2 cx_simd_load_u64x4 cx_simd_store_u64x4 cx_simd_load_i16x8 cx_simd_store_i16x8 "
         "cx_simd_load_i16x16 cx_simd_store_i16x16 cx_simd_load_u16x8 cx_simd_store_u16x8 cx_simd_load_u16x16 "
         "cx_simd_store_u16x16 cx_simd_load_i8x16 cx_simd_store_i8x16 cx_simd_load_i8x32 cx_simd_store_i8x32 "
         "cx_simd_load_u8x16 cx_simd_store_u8x16 cx_simd_load_u8x32 cx_simd_store_u8x32 cx_simd_min_f32x4 "
         "cx_simd_max_f32x4 cx_simd_min_f32x8 cx_simd_max_f32x8 cx_simd_min_f64x2 cx_simd_max_f64x2 "
         "cx_simd_min_f64x4 cx_simd_max_f64x4"},
        // A plugin's budget and a full stack stop a call wherever it is, which isn't the function's doing.
        {"",
         "CX_FUEL_TICK CX_FUEL_CHARGE CX_FUEL_ENTER CX_STACK_ENTER CX_PLUGIN_TICK CX_PLUGIN_ENTER CX_PLUGIN_CHARGE "
         "cx_fuel_out cx_stack_out cx_plugin_ticked cx_plugin_charged cx_plugin_poll"},
        {"E",
         "cx_arg_count cx_arg cx_arg_len cx_env_elevated cx_env_user_id cx_script cx_script_len"},
        {"G",
         "cx_test_name cx_test_name_len cx_test_part cx_test_named cx_sync_serial cx_sync_order_globals "
         "cx_test_dirty cx_registration"},
        {"T",
         "cx_workers cx_drop_Thread cx_thread_name_len"},
        {"f",
         "cx_panic_caught_done"},
        {"l",
         "cx_alloc_live"},
        {"p",
         "cx_panic_begin cx_panic_end cx_panic_capacity_held cx_panic_index "
         "cx_panic_div_zero cx_panic_unwrap cx_panic_unwrap_err cx_panic_insert cx_panic_set_len "
         "cx_panic_capacity cx_panic_order cx_panic_truncate cx_panic_radix cx_panic_slice cx_panic_elements "
         "cx_table_buckets_for cx_panic_key cx_panic_handle cx_panic_range cx_panic_text cx_panic_marks "
         "cx_panic_key_marks cx_panic_load_factor cx_panic_table_size cx_oh_new cx_oh_array_size "
         "cx_oh_reserve_size cx_string_truncate cx_str_slice cx_slice_end cx_index "
         "CX_DIV_SMALL CX_DIV_SIGNED CX_DIV_UNSIGNED cx_div_i8 "
         "cx_rem_i8 cx_div_i16 cx_rem_i16 cx_div_i32 cx_rem_i32 cx_div_i64 cx_rem_i64 cx_div_u8 cx_rem_u8 "
         "cx_div_u16 cx_rem_u16 cx_div_u32 cx_rem_u32 cx_rem_loop_u32 cx_div_u64 cx_rem_u64 cx_div_usize cx_rem_usize "
         "cx_floor_div_i8 cx_floor_mod_i8 cx_floor_div_i16 cx_floor_mod_i16 cx_floor_div_i32 cx_floor_mod_i32 "
         "cx_floor_div_i64 cx_floor_mod_i64"},
        {"s",
         "CX_SPIN_PAUSE"},
        {"t",
         "cx_out_gone cx_err_end"},
        {"y",
         "cx_sync_wake_one cx_sync_wake_all cx_sync_event_set cx_sync_lock_give "
         "cx_zse_stream_params cx_arm_features"},
        {"pT",
         "cx_thread_stopping cx_thread_name"},
        {"tF",
         "cx_log_ready cx_log_level cx_log_set_level cx_log_start_ms cx_log_pid"},
        {"yC",
         "cx_clock_ns cx_clock_unix_ms"},
        {"yE",
         "cx_env_native_arch"},
        {"s",
         "cx_zlib_crc32 cx_inflate_start cx_inflate"},
        {"yt",
         "cx_out_is_terminal"},
        {"afE",
         "cx_env_user_name"},
        {"fly",
         "cx_sync_event_drop "
         "cx_free cx_drop_Arena cx_xze_end cx_bz2_end cx_bz2e_take cx_zstd_end cx_table_free cx_jt_free "
         "cx_jt_forget_order cx_drop_String cx_drop_skey cx_keep cx_keep_String"},
        {"flpyT", "cx_queue_next"},
        {"lpT",
         "cx_queue_sender cx_queue_share_sender cx_queue_share_receiver cx_copy_Sender "
         "cx_copy_Receiver cx_copy_Thread cx_copy_Library"},
        {"ltF",
         "cx_log_text cx_log_to_file"},
        {"lyt",
         "cx_out_flush cx_out_flush_checked cx_err_begin"},
        {"pwT",
         "cx_thread_join"},
        {"pyT",
         "cx_thread_set_name"},
        {"syC",
         "cx_clock_thread_cpu_ns"},
        {"wyG",
         "cx_panic_hook_wait"},
        {"wyT",
         "cx_thread_sleep"},
        {"afyE",
         "cx_env_get"},
        {"alpG",
         "cx_global_cell"},
        {"alpy",
         "cx_sync_event_new cx_sync_event_given "
         "cx_alloc cx_arena_new cx_arena_more cx_table_alloc cx_jt_keep_order cx_arena_grow"},
        {"flyT",
         "cx_drop_Sender cx_drop_Receiver"},
        {"lpwG",
         "cx_global_take"},
        {"lpyG",
         "cx_global_put"},
        {"lpyR",
         "cx_crypto_random"},
        {"lwyG",
         "cx_panic_hook_done"},
        {"lytF",
         "cx_log_write"},
        {"aflpy",
         "cx_panic_caught_trace cx_realloc cx_grow_to cx_deque_grow_to cx_arena_reset cx_sort_i8 "
         "cx_sort_i16 cx_sort_i32 cx_sort_i64 cx_sort_u8 cx_sort_u16 cx_sort_u32 cx_sort_u64 cx_sort_usize "
         "cx_sort_char cx_sort_rune cx_sort_bool cx_sort_total_f32 cx_sort_total_f64 cx_string_grow_to "
         "cx_string_push_rune_to cx_string_reserve cx_case_lower cx_case_upper cx_text_replace cx_text_repeat "
         "cx_text_pad cx_text_split cx_text_split_first cx_text_split_into cx_text_split_whitespace cx_text_lines "
         "cx_text_join cx_text_join_str cx_lz4_decode cx_jpg_scan cx_bz2_run "
         "cx_jt_new_node cx_jt_alloc_node cx_jt_resize cx_jt_treeify_bin cx_jt_reserve cx_jt_order_add cx_grow cx_deque_grow "
         "cx_string_push_bytes cx_string_push_rune cx_string_push_str cx_string_push_u64 cx_string_push_i64 "
         "cx_string_push_bool cx_string_prealloc"},
        {"afltF",
         "cx_log_config"},
        {"aflyC",
         "cx_clock_local_offset cx_clock_zone_abbreviation"},
        {"afpyG",
         "cx_panic_hook_arm"},
        {"alpyT",
         "cx_queue_new"},
        {"alpyc",
         "cx_copy_Arena cx_copy_String cx_copy_String_fast cx_jt_copy cx_copy_skey"},
        {"alpwyT",
         "cx_pool_new"},
        {"alpwyt",
         "cx_out_write"},
        {"fswyT",
         "cx_pool_close"},
        {"aflpyT",
         "cx_queue_send cx_thread_spawn"},
        {"aflpyc",
         "cx_string_from cx_skey_long cx_string_interned cx_string_owned cx_string_part_of cx_skey_own "
         "cx_skey_take"},
        // `cx_isolate` gives back the threads a loop had when what it caught was a panic in one.
        {"aflpswy",
         "cx_isolate cx_panic_trace_read cx_panic_trace_mut cx_panic_trace_retain cx_panic_trace_release "
         "cx_trace_symbolize_count cx_trace_write cx_alloc_trim cx_argon2_hash cx_rsa_primes cx_rsa_from_primes "
         "cx_rsa_from_parts cx_rsa_public_der cx_rsa_public_setup cx_rsa_public_op cx_rsa_decrypt cx_rsa_size "
         "cx_xze_start cx_xz_blocks cx_zse_train cx_bz2e_compress cx_zstd_blocks cx_zse_compress cx_zse_compress_dict cx_zse_finalize "
         "cx_panic_trace_before_unload cx_panic_trace_purge_heap cx_trace_capture cx_trace_write_frames "
         "cx_trace_module_has_frames cx_trace_after_unload cx_trace_frames cx_trace_stacks cx_trace_place "
         "cx_deflate cx_zse_stream_job cx_trace_calx_pc cx_trace_inline_pc cx_threads_lock cx_threads_unlock cx_threads_first cx_thread_mine "
         "cx_thread_context cx_ctx_lines cx_looks_end cx_out_give_up cx_trace_is_chkstk cx_stack_capture "
         "cx_realloc_keep cx_alloc_report cx_globals_opened cx_globals_closed cx_dl_load cx_dl_symbol "
         "cx_dl_unload"},
        {"aflpwyT",
         "cx_set_workers"},
        {"aflpwyt",
         "cx_print_str cx_print_i64 cx_print_u64 cx_print_f64 cx_print_f32 cx_print_bool cx_print_char "
         "cx_print_rune cx_print_newline cx_in_read cx_format_i64 cx_format_u64 cx_format_str cx_format_rune "
         "cx_format_f64 cx_format_f32 cx_format_number"},
        {"aflpswyT",
         "cx_parallel cx_parallel_on"},
        {"aflpswyE",
         "cx_keyring_set cx_keyring_get cx_keyring_delete cx_keyring_result_len cx_keyring_result_copy "
         "cx_keyring_error_code"},
        {"aflpswyF",
         "cx_sqlite_open cx_sqlite_close cx_sqlite_limit cx_sqlite_busy_timeout cx_sqlite_read_only "
         "cx_sqlite_progress cx_sqlite_clear_progress cx_sqlite_cancel cx_sqlite_token_drop cx_sqlite_error_code "
         "cx_sqlite_error_len cx_sqlite_error_copy cx_sqlite_prepare cx_sqlite_release cx_sqlite_bind_null "
         "cx_sqlite_bind_int cx_sqlite_bind_real cx_sqlite_bind_text cx_sqlite_bind_blob "
         "cx_sqlite_parameter_count cx_sqlite_parameter_index cx_sqlite_step cx_sqlite_run cx_sqlite_reset "
         "cx_sqlite_clear cx_sqlite_column_count cx_sqlite_column_type cx_sqlite_column_bytes "
         "cx_sqlite_enable_memstatus cx_sqlite_column_int cx_sqlite_column_real cx_sqlite_column_text_len "
         "cx_sqlite_column_text_copy cx_sqlite_column_blob_len cx_sqlite_column_blob_copy "
         "cx_sqlite_column_name_len cx_sqlite_column_name_copy cx_sqlite_exec cx_sqlite_last_insert_id "
         "cx_sqlite_autocommit cx_sqlite_backup_start cx_sqlite_backup_step cx_sqlite_backup_pages "
         "cx_sqlite_backup_remaining cx_sqlite_backup_finish cx_sqlite_version_len cx_sqlite_version_copy "
         "cx_fs_absolute cx_fs_close cx_fs_copy cx_fs_current_dir cx_fs_error_code cx_fs_error_kind cx_fs_kind "
         "cx_fs_list cx_fs_list_typed cx_fs_lock cx_fs_make_dir cx_fs_make_link cx_fs_open cx_fs_create_new "
         "cx_fs_read cx_fs_read_link cx_fs_real_path cx_fs_remove_dir cx_fs_remove_file cx_fs_rename "
         "cx_fs_result_copy cx_fs_result_len cx_fs_seek cx_fs_set_current_dir cx_fs_set_mode cx_fs_disk_usage "
         "cx_fs_set_modified cx_fs_size cx_fs_stat cx_fs_stat_mode cx_fs_stat_kind cx_fs_handle_stat "
         "cx_fs_stat_modified cx_fs_stat_size cx_fs_sync cx_fs_temp_dir cx_fs_unlock cx_fs_write"},
        {"aflpswyN",
         "cx_net_local_peer cx_net_unread cx_net_delivered cx_net_let_go "
         "cx_http_tls_open cx_http_tls_start cx_http_tls_asking cx_http_tls_accept cx_http_tls_send "
         "cx_http_tls_unsent cx_http_tls_agreed "
         "cx_net_open cx_net_listen cx_net_connect cx_net_listen_local cx_net_connect_local cx_net_poll "
         "cx_net_pump cx_net_event_kind cx_net_event_conn cx_net_available cx_net_read cx_net_send cx_net_queued "
         "cx_net_send_file cx_net_close cx_net_abort cx_net_flush cx_net_waker cx_net_wake cx_net_wake_on_signal "
         "cx_net_hooks cx_tls_cert_new cx_tls_wipe cx_net_listen_tls cx_net_start_tls cx_net_tls_protocol "
         "cx_net_signalled cx_net_number cx_net_drain cx_net_peer cx_net_error_kind cx_net_error_code "
         "cx_net_udp_open cx_net_udp_port cx_net_udp_send cx_net_udp_size cx_net_udp_take cx_net_udp_join "
         "cx_net_udp_option cx_net_udp_close cx_net_interfaces cx_net_interfaces_copy cx_net_host_name "
         "cx_net_resolve cx_net_resolve_copy cx_net_socket cx_net_listen_socket cx_net_adopt "
         "cx_net_adopt_listener cx_net_pair cx_net_stop_listening cx_net_close_socket cx_net_unsent "
         "cx_net_unsent_copy cx_net_pause_listening cx_net_resume_listening cx_net_release cx_http_start "
         "cx_http_download cx_http_upload cx_http_public cx_http_version cx_http_times cx_http_done cx_http_wait "
         "cx_http_code cx_http_status cx_http_head_len cx_http_head cx_http_body_len cx_http_body "
         "cx_http_reason_len cx_http_reason cx_http_free cx_http_received cx_http_expected cx_http_wake_on "
         "cx_http_open cx_http_stream_head cx_http_stream_read cx_http_stream_ready cx_http_taken_len "
         "cx_http_taken cx_http_stream_close cx_http_ws_wake cx_http_ws_wake_on cx_http_ws_open cx_http_ws_state "
         "cx_http_ws_wait_open cx_http_ws_idle_ms cx_http_ws_send cx_http_ws_receive cx_http_ws_taken_len "
         "cx_http_ws_taken cx_http_ws_code cx_http_ws_text_len cx_http_ws_text cx_http_ws_close"},
        {"aflpswyP",
         "cx_proc_available cx_proc_close_input cx_proc_code cx_proc_confine_ready cx_proc_confine_remove "
         "cx_proc_confine_setup cx_proc_confine_supported cx_proc_error_code cx_proc_error_kind cx_proc_exe "
         "cx_proc_free cx_proc_full_speed cx_proc_group cx_proc_group_free cx_proc_id cx_proc_kill "
         "cx_proc_kill_tree cx_proc_line cx_proc_machine_cpu cx_proc_machine_memory cx_proc_machine_processors "
         "cx_proc_machine_up cx_proc_poll cx_proc_result_copy cx_proc_result_len cx_proc_send_signal "
         "cx_proc_set_affinity cx_proc_signal cx_proc_usage cx_proc_some cx_proc_some_errors cx_proc_spawn "
         "cx_proc_exec cx_proc_reap cx_proc_error_file cx_proc_find cx_proc_pid_usage cx_proc_pid_signal "
         "cx_proc_state cx_proc_stop cx_proc_take cx_proc_wait cx_proc_waker cx_proc_wake cx_proc_wake_on "
         "cx_proc_wait_any cx_proc_wait_exit cx_proc_which cx_proc_write cx_process_cpu_ns cx_process_exit "
         "cx_process_memory cx_process_memory_limit cx_process_processors cx_signal_handle cx_signal_take "
         "cx_signal_pending cx_signal_wait cx_signal_raise cx_signal_hold cx_signal_service"},
        {"aflpswyR",
         "cx_rsa_generate cx_rsa_encrypt cx_rsa_private_op"},
        {"aflpswyT",
         "cx_queue_wait cx_queue_wait_for cx_stacks_prepare cx_stacks_id cx_stacks_look cx_stacks_free "
         "cx_stacks_count cx_stacks_number cx_stacks_call cx_stacks_text cx_stacks_text_len "
         "cx_stacks_context_text cx_stacks_context_len cx_stacks_context_values cx_stacks_context_value "
         "cx_stacks_settle cx_stacks_names cx_stacks_names_text cx_stacks_names_len cx_stacks_names_free "
         "cx_stacks_place cx_stacks_exit_in"},
        {"aflpswyX",
         "cx_sched_inside cx_sched_claim cx_sched_release cx_sched_begin cx_sched_end cx_sched_steps cx_sched_step "
         "cx_sched_ran cx_sched_thread "
         "cx_sched_depends cx_sched_text cx_sched_text_len cx_sched_choose cx_sched_point cx_sched_place "
         "cx_parallel_order "
         "cx_start cx_finish cx_exit_status cx_test_start cx_test_worker_next cx_test_worker_done cx_export_enter "
         "cx_callback_enter cx_callback_leave cx_foreign_threads cx_plugin_heap_new cx_plugin_heap_reset "
         "cx_plugin_heap_free cx_plugin_heap_info cx_plugin_memory cx_plugin_call cx_plugin_call_out "
         "cx_plugin_call_slots cx_plugin_bind cx_plugin_set_interrupt cx_lib_open cx_lib_find cx_lib_has "
         "cx_lib_path cx_lib_close cx_drop_Library cx_clib_open cx_clib_error_len cx_clib_error_copy "
         "cx_clib_symbol cx_clib_close cx_plugin_set_interrupt_position cx_plugin_set_interrupt_timing "
         "cx_staticlib_call"},
        {"aflpswyt",
         "cx_term_at_exit cx_term_cooked cx_term_raw cx_term_read cx_term_size cx_print_handle"},
        {"swy",
         "cx_sync_event_reset"},
        {"alpwy",
         "cx_sync_lock_new cx_sync_order_node cx_sync_order_before cx_sync_order_held"},
        {"flwy",
         "cx_sync_lock_drop cx_sync_order_forget"},
        {"lpwyT",
         "cx_sync_lock_take"},
        {"lpswyT",
         "cx_sync_wait cx_sync_wait_any"},
    };
    return rows;
}

// The functions of the templates in calx_sort.h, calx_heap.h, calx_slots.h and calx_btree.h that the
// emitter's C calls, by the end of their names. `drops` and `copies` say whether one frees or copies what
// the list or table holds. All of them compare.
const std::vector<TemplateRow>& template_rows() {
    static const std::vector<TemplateRow> rows = {
        {"calx_sort.h", "", "aflpy", false, false},
        {"calx_heap.h", "_push", "aflpy", false, false},
        {"calx_heap.h", "_pop", "", false, false},
        {"calx_heap.h", "_take", "", false, false},
        {"calx_heap.h", "_remove_marked", "aflpy", true, false},
        {"calx_slots.h", "_find", "", false, false},
        {"calx_slots.h", "_at", "p", false, false},
        {"calx_slots.h", "_handles", "", false, false},
        {"calx_slots.h", "_take", "", false, false},
        {"calx_slots.h", "_insert", "aflpy", false, false},
        {"calx_slots.h", "_reserve", "aflpy", false, false},
        {"calx_slots.h", "_clear", "", true, false},
        {"calx_slots.h", "_drop", "fly", true, false},
        {"calx_slots.h", "_copy", "alpyc", false, true},
        {"calx_btree.h", "_lower", "", false, false},
        {"calx_btree.h", "_upper", "", false, false},
        {"calx_btree.h", "_seek", "", false, false},
        {"calx_btree.h", "_find", "", false, false},
        {"calx_btree.h", "_at", "", false, false},
        {"calx_btree.h", "_has", "", false, false},
        {"calx_btree.h", "_near", "", false, false},
        {"calx_btree.h", "_put", "alpy", true, true},
        {"calx_btree.h", "_del", "fly", true, false},
        {"calx_btree.h", "_pop", "fly", true, false},
        {"calx_btree.h", "_clear", "fly", true, false},
        {"calx_btree.h", "_copy", "alpyc", false, true},
    };
    return rows;
}

}  // namespace calx
