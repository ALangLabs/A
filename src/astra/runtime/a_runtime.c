#include "a_runtime_internal.h"


/* builtin table: order must match the enum in a_runtime.h */
static const struct { const char *name; a_builtin_fn fn; } g_builtins[A_BI_COUNT] = {
    { "print", bi_print }, { "eprint", bi_eprint }, { "len", bi_len },
    { "str", bi_str }, { "int", bi_int }, { "float", bi_float },
    { "bool", bi_bool }, { "abs", bi_abs }, { "min", bi_min },
    { "max", bi_max }, { "sum", bi_sum }, { "pow", bi_pow },
    { "sqrt", bi_sqrt }, { "sin", bi_sin }, { "cos", bi_cos },
    { "tan", bi_tan }, { "asin", bi_asin }, { "acos", bi_acos },
    { "atan", bi_atan }, { "exp", bi_exp }, { "log", bi_log },
    { "floor", bi_floor }, { "ceil", bi_ceil }, { "round", bi_round },
    { "trunc", bi_trunc }, { "random", bi_random }, { "random_int", bi_random_int },
    { "range", bi_range }, { "set", bi_set }, { "tuple", bi_tuple },
    { "list", bi_list }, { "dict", bi_dict }, { "map", bi_map },
    { "filter", bi_filter }, { "any", bi_any }, { "all", bi_all },
    { "some", bi_some }, { "ok", bi_ok }, { "err", bi_err },
    { "panic", bi_panic }, { "assert", bi_assert }, { "assert_eq", bi_assert_eq },
    { "input", bi_input }, { "read_file", bi_read_file }, { "write_file", bi_write_file },
    { "append_file", bi_append_file }, { "file_exists", bi_file_exists },
    { "list_dir", bi_list_dir }, { "remove_file", bi_remove_file },
    { "create_dir", bi_create_dir }, { "remove_dir", bi_remove_dir },
    { "rename", bi_rename }, { "current_dir", bi_current_dir },
    { "repr", bi_repr }, { "type", bi_type }, { "isinstance", bi_isinstance },
    { "join", bi_join }, { "sorted", bi_sorted }, { "reversed", bi_reversed },
    { "enumerate", bi_enumerate }, { "zip", bi_zip }, { "reduce", bi_reduce },
    { "log2", bi_log2 }, { "log10", bi_log10 }, { "atan2", bi_atan2 }, { "flush", bi_flush },
    { "i8", bi_i8 }, { "i16", bi_i16 }, { "i32", bi_i32 }, { "u8", bi_u8 },
    { "u16", bi_u16 }, { "u32", bi_u32 }, { "f32", bi_f32 },
    { "ctz", bi_ctz }, { "clz", bi_clz }, { "popcount", bi_popcount },
    { "bswap", bi_bswap }, { "rotl", bi_rotl }, { "rotr", bi_rotr },
    { "fma", bi_fma }, { "fabs", bi_fabs }, { "copysign", bi_copysign },
    { "smin", bi_smin }, { "smax", bi_smax }, { "umin", bi_umin },
    { "umax", bi_umax },
    { "sadd_overflow", bi_sadd_ovf }, { "ssub_overflow", bi_ssub_ovf },
    { "smul_overflow", bi_smul_ovf }, { "uadd_overflow", bi_uadd_ovf },
    { "usub_overflow", bi_usub_ovf }, { "umul_overflow", bi_umul_ovf },
    { "expect", bi_expect }, { "likely", bi_likely }, { "unlikely", bi_unlikely },
    { "env_get", bi_env_get },
    { "now", bi_time_now }, { "sleep", bi_time_sleep },
    { "terminal_isatty", bi_terminal_isatty },
    { "terminal_raw_mode", bi_terminal_raw_mode },
    { "terminal_read_char", bi_terminal_read_char },
    { "terminal_read_char_ms", bi_terminal_read_char_ms },
    { "terminal_write", bi_terminal_write },
    { "terminal_flush", bi_terminal_flush },
    { "terminal_size", bi_terminal_size },
    { "terminal_home", bi_terminal_home },
    { "repl_eval", bi_repl_eval },
    { "json_parse", bi_json_parse }, { "json_stringify", bi_json_stringify },
    { "json_pretty", bi_json_pretty }, { "json_is_valid", bi_json_is_valid },
    { "json_get", bi_json_get }, { "json_at", bi_json_at },
    { "json_len", bi_json_len }, { "json_has", bi_json_has },
    { "json_keys", bi_json_keys }, { "json_type", bi_json_kind },
    { "json_as_str", bi_json_as_str }, { "json_as_int", bi_json_as_int },
    { "json_as_float", bi_json_as_float }, { "json_as_bool", bi_json_as_bool },
    { "json_as_array", bi_json_as_array }, { "json_as_map", bi_json_as_map },
    { "repl_quiet", bi_repl_quiet },
    { "binary_encode", bi_binary_encode }, { "binary_decode", bi_binary_decode },
    { "log_set_level", bi_log_set_level }, { "log_set_json", bi_log_set_json },
    { "log_debug", bi_log_debug }, { "log_info", bi_log_info },
    { "log_warn", bi_log_warn }, { "log_error", bi_log_error },
    { "metrics_counter", bi_metrics_counter }, { "metrics_gauge", bi_metrics_gauge },
    { "metrics_histogram", bi_metrics_histogram }, { "metrics_render", bi_metrics_render },
    { "metrics_reset", bi_metrics_reset },
    { "trace_start", bi_trace_start }, { "trace_end", bi_trace_end },
    { "trace_current", bi_trace_current },
    { "trace_set_attribute", bi_trace_set_attribute },
    { "trace_add_event", bi_trace_add_event },
    { "trace_inject", bi_trace_inject }, { "trace_extract", bi_trace_extract },
    { "trace_spans", bi_trace_spans }, { "trace_reset", bi_trace_reset },
    { "net_resolve", bi_net_resolve }, { "net_tls_available", bi_net_tls_available },
    { "arena_new", bi_arena_new }, { "arena_pool", bi_arena_pool },
    { "arena_region", bi_arena_region }, { "arena_alloc", bi_arena_alloc },
    { "arena_release", bi_arena_release }, { "arena_reset", bi_arena_reset },
    { "arena_used", bi_arena_used }, { "arena_total", bi_arena_total },
    { "unsafe_get", bi_unsafe_get }, { "unsafe_set", bi_unsafe_set },
    { "unsafe_address_of", bi_unsafe_address_of }, { "unsafe_load", bi_unsafe_load },
    { "unsafe_store", bi_unsafe_store }, { "unsafe_offset", bi_unsafe_offset },
    { "py_call", bi_py_call }, { "py_buffer", bi_py_buffer },
    { "py_import_module", bi_py_import_module },
    { "py_try_import_module", bi_py_try_import_module },
    { "py_getattr", bi_py_getattr_builtin },
    { "py_try_getattr", bi_py_try_getattr_builtin },
    { "py_setattr", bi_py_setattr_builtin },
    { "py_hasattr", bi_py_hasattr },
    { "py_delattr", bi_py_delattr },
    { "py_getitem", bi_py_getitem_builtin },
    { "py_setitem", bi_py_setitem_builtin },
    { "py_delitem", bi_py_delitem },
    { "py_call_obj", bi_py_call_obj },
    { "py_try_call_obj", bi_py_try_call_obj },
    { "py_call_method", bi_py_call_method_builtin },
    { "py_try_call_method", bi_py_try_call_method_builtin },
    { "py_is_pyobject", bi_py_is_pyobject },
    { "py_str", bi_py_str_builtin },
    { "py_repr", bi_py_repr_builtin },
    { "py_len", bi_py_len_builtin },
    { "py_contains", bi_py_contains_builtin },
    { "py_truthy", bi_py_truthy_builtin },
    { "py_type", bi_py_type_builtin },
    { "py_buffer_info", bi_py_buffer_info },
    { "json_set", bi_json_set }, { "json_delete", bi_json_delete },
    { "struct_name", bi_struct_name }, { "struct_methods", bi_struct_methods },
    { "fn_signature", bi_fn_signature }, { "fn_doc", bi_fn_doc },
    { "file_size", bi_file_size },
    { "linalg_dot", bi_linalg_dot },
    { "linalg_matvec", bi_linalg_matvec },
    { "linalg_matvec_t", bi_linalg_matvec_t },
    { "net_tcp_connect", bi_net_tcp_connect }, { "net_send", bi_net_send },
    { "net_recv", bi_net_recv }, { "net_close", bi_net_close },
    { "net_set_timeout", bi_net_set_timeout },
    { "net_local_port", bi_net_local_port },
    { "net_tls_connect", bi_net_tls_connect },
    { "net_recv_status", bi_net_recv_status },
    { "read_bytes", bi_read_bytes }, { "write_bytes", bi_write_bytes },
    { "net_tcp_listen", bi_net_tcp_listen }, { "net_accept", bi_net_accept },
    { "net_set_nonblocking", bi_net_set_nonblocking }, { "net_poll", bi_net_poll },
    { "net_udp_socket", bi_net_udp_socket }, { "net_udp_bind", bi_net_udp_bind },
    { "net_udp_send", bi_net_udp_send }, { "net_udp_recv", bi_net_udp_recv },
    { "net_send_bytes", bi_net_send_bytes }, { "net_recv_bytes", bi_net_recv_bytes },
    { "net_tls_wrap", bi_net_tls_wrap }, { "net_inflate_bytes", bi_net_inflate_bytes },
    { "net_inflate_available", bi_net_inflate_available },
    { "linalg_matmul", bi_linalg_matmul },
    { "linalg_softmax", bi_linalg_softmax },
    { "linalg_attention", bi_linalg_attention },
    { "bytes_decode_utf8", bi_bytes_decode_utf8 },
    { "str_encode_utf8", bi_str_encode_utf8 },
    { "net_recv_exact", bi_net_recv_exact },
    { "net_recv_body", bi_net_recv_body },
    { "net_recv_body_all", bi_net_recv_body_all },
    { "bytes_new", bi_bytes_new },
    { "bytes_append", bi_bytes_append },
    { "bytes_to_str", bi_bytes_to_str },
    { "net_recv_buf", bi_net_recv_buf },
    { "net_recv_buf_all", bi_net_recv_buf_all },
    { "move", bi_move }, { "borrow", bi_borrow },
    { "borrow_mut", bi_borrow_mut }, { "copy", bi_copy },
    /* os module */
    { "os_chdir", os_chdir }, { "os_getpid", os_getpid },
    { "os_getppid", os_getppid }, { "os_getuid", os_getuid },
    { "os_geteuid", os_geteuid }, { "os_getgid", os_getgid },
    { "os_getegid", os_getegid }, { "os_getlogin", os_getlogin },
    { "os_cpu_count", os_cpu_count }, { "os_uname", os_uname },
    { "os_stat", os_stat }, { "os_lstat", os_lstat },
    { "os_access", os_access }, { "os_chmod", os_chmod },
    { "os_symlink", os_symlink }, { "os_link", os_link },
    { "os_readlink", os_readlink }, { "os_utime", os_utime },
    { "os_mkdir", os_mkdir }, { "os_rmdir", os_rmdir },
    { "os_truncate", os_truncate }, { "os_environ", os_environ_all },
    { "os_setenv", os_setenv }, { "os_unsetenv", os_unsetenv },
    { "os_system", os_system }, { "os_urandom", os_urandom },
    { "os_getenv", os_getenv },
    /* os system-level extensions (appended; order matches A_BI_OS_* enum) */
    { "os_getloadavg", os_getloadavg },
    { "os_gethostname", os_gethostname }, { "os_umask", os_umask },
    { "os_getpagesize", os_getpagesize }, { "os_chown", os_chown },
    { "os_ismount", os_ismount }, { "os_disk_usage", os_disk_usage },
    { "os_popen", os_popen }, { "os_kill", os_kill }, { "os_exit", os_exit },
    { "divmod", bi_divmod },
    { "f32s", bi_f32s },
    { "fib_spawn", bi_fib_spawn }, { "fib_join", bi_fib_join },
    { "fib_done", bi_fib_done }, { "fib_cancel", bi_fib_cancel },
    /* math elementwise/reduction kernels (appended; order matches
       A_BI_MATH_EW_* enum) */
    { "math_ew_un", bi_math_ew_un }, { "math_ew_bin", bi_math_ew_bin },
    { "math_ew_bin_scalar", bi_math_ew_bin_scalar },
    { "math_ew_reduce", bi_math_ew_reduce },
    /* batched matmul / batched vec-mat einsum (order matches
       A_BI_LINALG_BMM / A_BI_LINALG_EINSUM2) */
    { "linalg_bmm", bi_linalg_bmm },
    { "linalg_einsum2", bi_linalg_einsum2 },
    /* kernel_ops dense-array kernels (same order as the A_BI_KERNELS_*
       enum values) */
    { "kernels_fused_add", kernels_fused_add }, { "kernels_fused_sub", kernels_fused_sub },
    { "kernels_fused_mul", kernels_fused_mul }, { "kernels_fused_div", kernels_fused_div },
    { "kernels_fused_mul_add", kernels_fused_mul_add }, { "kernels_fused_scale", kernels_fused_scale },
    { "kernels_fused_clamp", kernels_fused_clamp }, { "kernels_dot", kernels_dot },
    { "kernels_reduce_sum", kernels_reduce_sum }, { "kernels_reduce_max", kernels_reduce_max },
    { "kernels_reduce_min", kernels_reduce_min }, { "kernels_reduce_mean", kernels_reduce_mean },
    { "kernels_reduce_argmax", kernels_reduce_argmax }, { "kernels_reduce_argmin", kernels_reduce_argmin },
    { "kernels_matvec", kernels_matvec }, { "kernels_matmul", kernels_matmul },
    { "kernels_transpose", kernels_transpose }, { "kernels_relu", kernels_relu },
    { "kernels_sigmoid", kernels_sigmoid }, { "kernels_tanh", kernels_tanh },
    { "kernels_normalize", kernels_normalize }, { "kernels_bias_relu", kernels_bias_relu },
    { "kernels_softmax", kernels_softmax }, { "kernels_softmax_rows", kernels_softmax_rows },
    { "kernels_fused_pow", kernels_fused_pow }, { "kernels_fused_min", kernels_fused_min },
    { "kernels_fused_max", kernels_fused_max }, { "kernels_fused_sqrt", kernels_fused_sqrt },
    { "kernels_fused_exp", kernels_fused_exp }, { "kernels_fused_log", kernels_fused_log },
    { "kernels_fused_reciprocal", kernels_fused_reciprocal }, { "kernels_reduce_prod", kernels_reduce_prod },
    { "kernels_reduce_var", kernels_reduce_var }, { "kernels_reduce_std", kernels_reduce_std },
    { "kernels_reduce_norm", kernels_reduce_norm }, { "kernels_outer", kernels_outer },
    { "kernels_eye", kernels_eye }, { "kernels_zeros", kernels_zeros },
    { "kernels_ones", kernels_ones }, { "kernels_full", kernels_full },
    { "kernels_trace", kernels_trace }, { "kernels_diag", kernels_diag },
    { "kernels_reshape", kernels_reshape }, { "kernels_gelu", kernels_gelu },
    { "kernels_silu", kernels_silu }, { "kernels_elu", kernels_elu },
    { "kernels_leaky_relu", kernels_leaky_relu }, { "kernels_softplus", kernels_softplus },
    { "kernels_mish", kernels_mish }, { "kernels_rms_norm", kernels_rms_norm },
    { "kernels_layer_norm", kernels_layer_norm }, { "kernels_layer_norm_rows", kernels_layer_norm_rows },
    { "kernels_attention_scores", kernels_attention_scores }, { "kernels_attention", kernels_attention },
    { "kernels_conv1d", kernels_conv1d }, { "kernels_max_pool1d", kernels_max_pool1d },
    { "kernels_avg_pool1d", kernels_avg_pool1d }, { "kernels_quantize_int8", kernels_quantize_int8 },
    { "kernels_dequantize_int8", kernels_dequantize_int8 },
    { "kernels_log_softmax", kernels_log_softmax },
    { "kernels_dt_round", kernels_dt_round }, { "kernels_dt_round_arr", kernels_dt_round_arr },
    { "kernels_dt_bits", kernels_dt_bits }, { "kernels_dt_bits_arr", kernels_dt_bits_arr },
    { "kernels_dt_from_bits", kernels_dt_from_bits },
    { "kernels_dt_from_bits_arr", kernels_dt_from_bits_arr },
    { "kernels_dt_name", kernels_dt_name }, { "kernels_dt_itemsize", kernels_dt_itemsize },
    { "kernels_linear", kernels_linear }, { "kernels_matmul_nt", kernels_matmul_nt },
    { "kernels_matmul_tn", kernels_matmul_tn }, { "kernels_colsum", kernels_colsum },
    { "f32list", bi_f32list },
    { "array_dtype", bi_array_dtype },
    { "bulk_decode", bi_bulk_decode },
    { "arr_shares_memory", bi_arr_shares_memory },
    /* process argument list (appended so existing builtin ids stay stable) */
    { "os_argv", os_argv },
    { "f16s", bi_f16s },
    { "bf16s", bi_bf16s },
    /* std:nn row kernels (order matches A_BI_MATH_EW_NORM/SOFTMAX) */
    { "math_ew_norm", bi_math_ew_norm },
    { "math_ew_softmax", bi_math_ew_softmax },
    { "linalg_matvec_add_t", bi_linalg_matvec_add_t },
};

static aval g_builtin_objs[A_BI_COUNT];

/* GC root provider: the builtin fn objects live only in this static
   table, so the collector must mark them on every pass. */
static void builtin_objs_gc_roots(void) {
    for (uint64_t i = 0; i < A_BI_COUNT; ++i) a_gc_mark_aval(g_builtin_objs[i]);
}
static int g_builtin_gc_hooked;
static void builtin_objs_gc_hook(void) {
    if (!g_builtin_gc_hooked) {
        g_builtin_gc_hooked = 1;
        a_gc_add_root_cb(builtin_objs_gc_roots);
    }
}

aval a_builtin(uint64_t id) {
    if (id >= A_BI_COUNT) panicf("invalid builtin id %llu", (unsigned long long)id);
    builtin_objs_gc_hook();
#if A_PAR_REAL
    /* Lazy init runs on pool workers too (generated code resolves builtins
       through a_builtin on whatever thread executes it). Publish with
       acquire/release so a racing thread never observes a half-built FNON;
       a lost CAS just leaks one extra immutable fnon object. */
    aval v = __atomic_load_n(&g_builtin_objs[id], __ATOMIC_ACQUIRE);
    if (v) return v;
    aval nv = fnon_new_raw((uint64_t)(uintptr_t)g_builtins[id].fn,
                           A_NONE, g_builtins[id].name,
                           FNON_BUILTIN, NPARAMS_UNKNOWN);
    a_promote(nv);   /* escapes into the file-static builtin table */
    aval expected = 0;
    __atomic_compare_exchange_n(&g_builtin_objs[id], &expected, nv, 0,
                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    return __atomic_load_n(&g_builtin_objs[id], __ATOMIC_ACQUIRE);
#else
    if (g_builtin_objs[id] == 0)
        g_builtin_objs[id] = fnon_new_raw((uint64_t)(uintptr_t)g_builtins[id].fn,
                                          A_NONE, g_builtins[id].name,
                                          FNON_BUILTIN, NPARAMS_UNKNOWN);
    return g_builtin_objs[id];
#endif
}

aval a_bi_call(uint64_t id, uint64_t n, aval *argv) {
    if (id >= A_BI_COUNT) panicf("invalid builtin id %llu", (unsigned long long)id);
    return g_builtins[id].fn(n, argv);
}

int64_t a_int_full(aval v) { return int_val_full(v); }

uint64_t a_builtin_count(void) { return (uint64_t)A_BI_COUNT; }

const char *a_builtin_name(uint64_t id) {
    return id < A_BI_COUNT ? g_builtins[id].name : "<unknown>";
}

/* ------------------------------------------------------------------ */
/* printing / panic / init                                             */
/* ------------------------------------------------------------------ */

static void printv(FILE *f, uint64_t n, aval *argv) {
    /* One scratch buffer for the whole call: formatting each argument into
       a fresh Buf meant a malloc+free pair per argument per print. */
    Buf b;
    buf_init(&b);
    for (uint64_t i = 0; i < n; ++i) {
        if (i) fputc(' ', f);
        b.len = 0;
        format_into(&b, argv[i], 0);
        if (b.len) fwrite(b.p, 1, b.len, f);
    }
    free(b.p);
    fputc('\n', f);
    fflush(f);
}

/* print/eprint with keyword options (sep/end/file). sep/end are string
 * avals or A_NONE for the defaults; file is A_NONE (default stream),
 * A_STDOUT, or A_STDERR. Like printv, output is flushed unconditionally so
 * `flush=` remains a compatible no-op. */
static FILE *print_opts_file(aval file, int is_stderr) {
    if (a_is_none(file)) return is_stderr ? stderr : stdout;
    if (file == A_STDOUT) return stdout;
    if (file == A_STDERR) return stderr;
    panicf("print(): file= expects a stream (stdout or stderr)");
    return stderr; /* unreachable */
}

aval a_print_opts(uint64_t n, aval *argv, aval sep, aval end, aval file,
                  int is_stderr) {
    if (a_rt_repl_quiet()) return A_NONE;
    FILE *f = print_opts_file(file, is_stderr);
    const char *sepS = " ";
    uint64_t sepN = 1;
    const char *endS = "\n";
    uint64_t endN = 1;
    if (!a_is_none(sep)) sepS = str_data(sep, &sepN);
    if (!a_is_none(end)) endS = str_data(end, &endN);
    Buf b;
    buf_init(&b);
    for (uint64_t i = 0; i < n; ++i) {
        if (i) fwrite(sepS, 1, (size_t)sepN, f);
        b.len = 0;
        format_into(&b, argv[i], 0);
        if (b.len) fwrite(b.p, 1, b.len, f);
    }
    free(b.p);
    fwrite(endS, 1, (size_t)endN, f);
    fflush(f);
    return A_NONE;
}

aval a_printv(uint64_t n, aval *argv) {
    if (a_rt_repl_quiet()) return A_NONE;
    printv(stdout, n, argv);
    return A_NONE;
}
aval a_eprintv(uint64_t n, aval *argv) {
    if (a_rt_repl_quiet()) return A_NONE;
    printv(stderr, n, argv);
    return A_NONE;
}

aval a_panic_msg(const char *msg) {
    panicf("%s", msg ? msg : "");
    return A_NONE;
}

static int g_runtime_ready = 0;

void a_runtime_init(void) {
    if (g_runtime_ready) return;
    g_runtime_ready = 1;
    srand((unsigned)time(NULL));
}





/* ---- codegen-support helpers (appended) ---- */
aval a_i64n(long long v) { return mkint_full((int64_t)v); }
int a_is_propagate(aval v) {
    if (a_is_none(v)) return 1;
    if (is_result(v) && !result_ok(v)) return 1;
    return 0;
}
aval a_match_fail(aval subj) {
    (void)subj;
    panicf("no match arm matched");
    return A_NONE;
}
aval a_list_push(aval list, aval v) {
    AArr *a = arr_of(list, "list");
    arr_push(a, v);
    return list;
}
aval a_list_append_int(aval list, aval v) {
    AObj *o = obj_of(list);
    if (o && o->type == T_LIST) {
        arr_push_int((AArr *)o, v);
        return A_NONE;
    }
    return a_list_append(list, v);
}
aval a_list_pack(aval v) {
    AObj *o = obj_of(v);
    if (o && o->type == T_LIST) arr_try_pack((AArr *)o);
    return v;
}
aval a_list_append(aval list, aval v) {
    AObj *o = obj_of(list);
    if (o && o->type == T_LIST) {
        /* Integers prefer packed int64 storage: an int-only list then costs
           8 bytes per element with no per-element heap object and no GC
           scanning, and indexing/sorting take the packed fast paths. A
           later non-int append transparently converts it back to aval
           storage (ARR_F_NOMIX stops the promotion scan repeating). */
        if (is_int_val(v)) arr_push_int((AArr *)o, v);
        else arr_push((AArr *)o, v);
        return A_NONE;
    }
    if (o && o->type == T_VIEW)
        panicf("Cannot 'append' a view.");
    aval args[1] = { v };
    return a_method(list, "append", 1, 0, args);
}
aval a_setattr(aval obj, const char *name, aval v) {
    /* field assignment: dicts store by key; opaque Python objects go
       through PyObject_SetAttrString; others panic */
    AObj *o = obj_of(obj);
    if (o && o->type == T_PYOBJ) return a_py_setattr(obj, name, v);
    if (o && is_dict_t(o->type)) {
        aval k = a_str_new(name, (uint64_t)strlen(name));
        a_dict_set(obj, k, v);
        return v;
    }
    panicf("Values of type '%s' have no field '%s'.", type_name_error_cstr(obj), name);
    return A_NONE;
}

#if !defined(_WIN32)
/* `a test` harness: fork per test so assertion panics don't stop the suite.
   Tests run in concurrent batches of up to `concurrency` children — each
   child has its own address space, so there is no shared-heap hazard, and
   results are printed in declaration order after each batch drains. A
   child's stderr (where panicf writes) is captured through a pipe exactly
   like the serial harness; pipes are drained with poll() while children
   run so a noisy test cannot deadlock on a full pipe buffer.
   A_TEST_JOBS=N overrides the batch size (1 = old serial behavior);
   the default is min(online CPUs, 32, n). */

typedef struct {
    pid_t pid;
    int fd;          /* read end of the child's stderr pipe */
    char *buf;       /* captured stderr (first A_TEST_CAPTURE bytes) */
    size_t len;
    int done;
    int status;
} ATestSlot;

#define A_TEST_CAPTURE 65536
#define A_TEST_MAX_JOBS 32

static int test_concurrency(uint64_t n) {
    long k;
    const char *e = getenv("A_TEST_JOBS");
    if (e && *e) {
        k = strtol(e, NULL, 10);
        if (k < 1) k = 1;
        if (k > A_TEST_MAX_JOBS) k = A_TEST_MAX_JOBS;
    } else {
        k = sysconf(_SC_NPROCESSORS_ONLN);
        if (k < 1) k = 1;
        if (k > A_TEST_MAX_JOBS) k = A_TEST_MAX_JOBS;
    }
    if ((uint64_t)k > n) k = (long)n;
    return (int)k;
}

static void slot_capture(ATestSlot *s, const char *data, ssize_t r) {
    /* Keep the first A_TEST_CAPTURE bytes; keep draining past that so the
       child never blocks on a full pipe. */
    if (s->len < A_TEST_CAPTURE) {
        size_t room = A_TEST_CAPTURE - s->len;
        size_t take = (size_t)r < room ? (size_t)r : room;
        memcpy(s->buf + s->len, data, take);
        s->len += take;
    }
}

/* Returns 1 on EOF (or a hard read error — treat the child as finished),
   0 when the pipe is drained for now (EAGAIN) and the child may live. */
static int slot_drain(ATestSlot *s) {
    char tmp[16384];
    for (;;) {
        ssize_t r = read(s->fd, tmp, sizeof(tmp));
        if (r > 0) { slot_capture(s, tmp, r); continue; }
        if (r == 0) return 1; /* EOF: every write end is closed */
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
        return 1; /* other errors: stop reading, reap the child */
    }
}

static void test_report(const char *name, const char *msg, int ok,
                        int *passed, int *failed) {
    if (ok) {
        printf("ok %s\n", name);
        ++*passed;
        return;
    }
    char m[8192];
    size_t ml = msg ? strlen(msg) : 0;
    if (ml >= sizeof(m)) ml = sizeof(m) - 1;
    if (msg && ml) memcpy(m, msg, ml);
    m[ml] = 0;
    char *p = m;
    if (strncmp(p, "error: ", 7) == 0) p += 7;
    /* Keep the FAILED summary to the panic message itself; the traceback
       section is noise in the one-line test report. */
    char *tb = strstr(p, "\nTraceback");
    if (tb) *tb = 0;
    /* Drop the source-location line (`  --> file:line`) too: the test report
       is a single line and must not embed machine-specific absolute paths. */
    char *loc = strstr(p, "\n  --> ");
    if (loc) *loc = 0;
    ml = strlen(p);
    while (ml > 0 && (p[ml - 1] == '\n' || p[ml - 1] == '\r')) p[--ml] = 0;
    printf("FAILED %s: %s\n", name, p);
    ++*failed;
}

int a_test_main(uint64_t n, const char * const *names, a_test_fn const *fns) {
    int passed = 0, failed = 0;
    int K = test_concurrency(n);
    if (K < 1) K = 1;
    fflush(stdout);
    for (uint64_t base = 0; base < n; base += (uint64_t)K) {
        int m = (int)((n - base) < (uint64_t)K ? (n - base) : (uint64_t)K);
        ATestSlot *slots = (ATestSlot *)calloc((size_t)m, sizeof(ATestSlot));
        if (!slots) { perror("calloc"); return 1; }
        int launched = 0;
        for (int j = 0; j < m; ++j) {
            int pfd[2];
            if (pipe(pfd) != 0) { perror("pipe"); break; }
            /* Non-blocking read side: drain loops must never stall. */
            fcntl(pfd[0], F_SETFL, fcntl(pfd[0], F_GETFL, 0) | O_NONBLOCK);
            /* Allocate the capture buffer before forking: allocating after
               fork meant a malloc failure left a live child whose pipe fd
               was never closed, reaped, or reported. */
            char *cbuf = (char *)malloc(A_TEST_CAPTURE + 1);
            if (!cbuf) { perror("malloc"); close(pfd[0]); close(pfd[1]); break; }
            pid_t pid = fork();
            if (pid == 0) {
                close(pfd[0]); dup2(pfd[1], 2); close(pfd[1]);
                int dn = open("/dev/null", 1);
                if (dn >= 0) { dup2(dn, 1); close(dn); }
                /* Generous argv: test fns are supposed to take no
                   parameters, but a test_* accidentally declared with
                   params would read past argv[0] — hand it a padded,
                   A_NONE-filled array so the OOB read stays in bounds
                   until sema rejects such tests at check time. */
                aval argv[16];
                for (int k = 0; k < 16; ++k) argv[k] = A_NONE;
                fns[base + (uint64_t)j](argv);
                fflush(stdout); fflush(stderr); _exit(0);
            }
            if (pid < 0) { perror("fork"); free(cbuf); close(pfd[0]); close(pfd[1]); break; }
            close(pfd[1]);
            slots[j].pid = pid;
            slots[j].fd = pfd[0];
            slots[j].buf = cbuf;
            ++launched;
        }
        /* Drain every live child's pipe until EOF, reaping as they exit. */
        int remaining = launched;
        while (remaining > 0) {
            struct pollfd pf[A_TEST_MAX_JOBS];
            ATestSlot *map[A_TEST_MAX_JOBS];
            nfds_t nf = 0;
            for (int j = 0; j < launched; ++j) {
                if (slots[j].done || slots[j].fd < 0) continue;
                pf[nf].fd = slots[j].fd;
                pf[nf].events = POLLIN;
                pf[nf].revents = 0;
                map[nf] = &slots[j];
                ++nf;
            }
            if (nf == 0) break;
            int pr = poll(pf, nf, -1);
            if (pr < 0) { if (errno == EINTR) continue; break; }
            for (nfds_t i = 0; i < nf; ++i) {
                ATestSlot *s = map[i];
                if (s->done) continue;
                if (pf[i].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) {
                    int eof = slot_drain(s);
                    if (eof || (pf[i].revents & POLLNVAL)) {
                        if (s->fd >= 0) { close(s->fd); s->fd = -1; }
                        int st = 0;
                        pid_t w;
                        do { w = waitpid(s->pid, &st, 0); }
                        while (w < 0 && errno == EINTR);
                        s->status = (w == s->pid) ? st : -1;
                        s->done = 1;
                        --remaining;
                    }
                }
            }
        }
        /* Reap/report in declaration order. */
        for (int j = 0; j < launched; ++j) {
            ATestSlot *s = &slots[j];
            if (!s->done) {
                /* Drain broke early (poll error): finish the child anyway. */
                slot_drain(s);
                if (s->fd >= 0) { close(s->fd); s->fd = -1; }
                int st = 0;
                pid_t w;
                do { w = waitpid(s->pid, &st, 0); }
                while (w < 0 && errno == EINTR);
                s->status = (w == s->pid) ? st : -1;
                s->done = 1;
            }
            int ok = WIFEXITED(s->status) && WEXITSTATUS(s->status) == 0;
            s->buf[s->len < A_TEST_CAPTURE ? s->len : A_TEST_CAPTURE] = 0;
            test_report(names[base + (uint64_t)j], s->buf, ok, &passed, &failed);
            free(s->buf);
        }
        free(slots);
        if (launched < m) break; /* fork/pipe failure: stop launching */
    }
    printf("\n%d passed, %d failed\n", passed, failed);
    return failed ? 1 : 0;
}
#else
/* Windows: no fork/pipe, so tests run serially in-process. A panicking
   test still aborts the suite (panicf exits the process), matching the
   single-test failure semantics of the POSIX harness minus isolation. */
int a_test_main(uint64_t n, const char * const *names, a_test_fn const *fns) {
    int passed = 0, failed = 0;
    for (uint64_t i = 0; i < n; ++i) {
        /* Padded argv, see the POSIX branch above. */
        aval argv[16];
        for (int k = 0; k < 16; ++k) argv[k] = A_NONE;
        fns[i](argv);
        printf("ok %s\n", names[i]);
        ++passed;
    }
    printf("\n%d passed, %d failed\n", passed, failed);
    return failed ? 1 : 0;
}
#endif

