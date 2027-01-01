#include "vm_lower.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int grow_array(void **ptr, size_t *cap, size_t need, size_t elem_size, size_t init_cap) {
    if (need <= *cap) return 1;
    size_t ncap = *cap ? *cap : init_cap;
    while (ncap < need) {
        if (ncap > SIZE_MAX / 2) return 0;
        ncap *= 2;
    }
    if (ncap > SIZE_MAX / elem_size) return 0;
    void *np = realloc(*ptr, ncap * elem_size);
    if (!np) return 0;
    *ptr = np;
    *cap = ncap;
    return 1;
}

typedef struct {
    char name[64];
} Sym;

typedef struct {
    char name[64];
    JboValueKind elem_kind;
    int64_t elem_size;
} ArrayMeta;

typedef struct {
    JboVmInsn *insns;
    size_t ncode;
    size_t code_capacity;
    size_t nargs;
    Sym *locals;
    size_t nlocals;
    size_t cap_locals;
    char name[64];
    char namespace[64];
    JboValueKind ret_type;
} BuildFunc;

struct JboVmModule {
    JboVmProgram prog;
    JboVmFunc *funcs;
    BuildFunc *bfuncs;
    size_t nfuncs;
    size_t cap_funcs;
    JboValue *consts;
    size_t nconsts;
    size_t cap_consts;
    char **strs;
    size_t nstrs;
    size_t cap_strs;
    JboVmLib *libs;
    size_t nlibs;
    size_t cap_libs;
    JboVmBind *binds;
    size_t nbinds;
    size_t cap_binds;
    JboVmStruct *structs;
    size_t nstructs;
    size_t cap_structs;
    Sym *globals;
    size_t nglobals;
    size_t cap_globals;
    ArrayMeta *arrays;
    size_t narrays;
    size_t cap_arrays;
    char err[256];
};

static void strip_inline_comment(char *line) {
    int in_str = 0;
    for (char *p = line; *p; ++p) {
        if (*p == '"' && (p == line || p[-1] != '\\')) in_str = !in_str;
        else if (*p == '#' && !in_str) { *p = 0; break; }
    }
}

static char *dup_str(JboVmModule *m, const char *s) {
    if (!grow_array((void **)&m->strs, &m->cap_strs, m->nstrs + 1, sizeof *m->strs, 64)) return NULL;
    size_t n = strlen(s);
    char *d = malloc(n + 1);
    if (!d) return NULL;
    memcpy(d, s, n + 1);
    m->strs[m->nstrs++] = d;
    return d;
}

static int add_const(JboVmModule *m, JboValue v) {
    if (v.kind == JBO_VAL_I64) {
        for (size_t i = 0; i < m->nconsts; ++i) {
            if (m->consts[i].kind == JBO_VAL_I64 && m->consts[i].as.i64 == v.as.i64)
                return (int)i;
        }
    }
    if (!grow_array((void **)&m->consts, &m->cap_consts, m->nconsts + 1, sizeof *m->consts, 64)) return -1;
    m->consts[m->nconsts] = v;
    return (int)m->nconsts++;
}

static int emit(BuildFunc *f, uint8_t op, int32_t a) {
    if (f->ncode == f->code_capacity) {
        if (f->code_capacity > INT32_MAX / 2 ||
            f->code_capacity > SIZE_MAX / sizeof *f->insns / 2)
            return 0;
        size_t capacity = f->code_capacity ? f->code_capacity * 2 : 64;
        JboVmInsn *insns = realloc(f->insns, capacity * sizeof *insns);
        if (!insns) return 0;
        f->insns = insns;
        f->code_capacity = capacity;
    }
    f->insns[f->ncode++] = (JboVmInsn){op, a};
    return 1;
}

static int64_t elem_size_of(JboValueKind k) {
    switch (k) {
    case JBO_VAL_I8: case JBO_VAL_U8: return 1;
    case JBO_VAL_I16: case JBO_VAL_U16: return 2;
    case JBO_VAL_I32: case JBO_VAL_U32: case JBO_VAL_F32: return 4;
    case JBO_VAL_I64: case JBO_VAL_U64: case JBO_VAL_F64: return 8;
    case JBO_VAL_PTR: return (int64_t)sizeof(void *);
    default: return 1;
    }
}

static int find_array(const JboVmModule *m, const char *name) {
    for (size_t i = 0; i < m->narrays; ++i)
        if (!strcmp(m->arrays[i].name, name)) return (int)i;
    return -1;
}

static int find_or_add_local(BuildFunc *f, const char *name, int add) {
    for (size_t i = 0; i < f->nlocals; ++i)
        if (!strcmp(f->locals[i].name, name)) return (int)i;
    if (!add) return -1;
    if (!grow_array((void **)&f->locals, &f->cap_locals, f->nlocals + 1, sizeof *f->locals, 16)) return -1;
    snprintf(f->locals[f->nlocals].name, sizeof f->locals[0].name, "%s", name);
    return (int)f->nlocals++;
}

static int find_or_add_global(JboVmModule *m, const char *name, int add) {
    for (size_t i = 0; i < m->nglobals; ++i)
        if (!strcmp(m->globals[i].name, name)) return (int)i;
    if (!add) return -1;
    if (!grow_array((void **)&m->globals, &m->cap_globals, m->nglobals + 1, sizeof *m->globals, 64)) return -1;
    snprintf(m->globals[m->nglobals].name, sizeof m->globals[0].name, "%s", name);
    return (int)m->nglobals++;
}

static int find_bind(const JboVmModule *m, const char *alias) {
    for (size_t i = 0; i < m->nbinds; ++i)
        if (!strcmp(m->binds[i].alias, alias)) return (int)i;
    return -1;
}

static int find_func(const JboVmModule *m, const char *name, const char *namespace) {
    for (size_t i = 0; i < m->nfuncs; ++i)
        if (!strcmp(m->bfuncs[i].name, name) &&
            !strcmp(m->bfuncs[i].namespace, namespace)) return (int)i;
    return -1;
}

static JboValueKind parse_kind(const char *s) {
    if (!strcmp(s, "void") || !strcmp(s, "noda")) return JBO_VAL_VOID;
    if (!strcmp(s, "i8"))   return JBO_VAL_I8;
    if (!strcmp(s, "i16"))  return JBO_VAL_I16;
    if (!strcmp(s, "i32"))  return JBO_VAL_I32;
    if (!strcmp(s, "i64") || !strcmp(s, "namcu")) return JBO_VAL_I64;
    if (!strcmp(s, "u8"))   return JBO_VAL_U8;
    if (!strcmp(s, "u16"))  return JBO_VAL_U16;
    if (!strcmp(s, "u32"))  return JBO_VAL_U32;
    if (!strcmp(s, "u64"))  return JBO_VAL_U64;
    if (!strcmp(s, "f32"))  return JBO_VAL_F32;
    if (!strcmp(s, "f64"))  return JBO_VAL_F64;
    if (!strcmp(s, "bool")) return JBO_VAL_BOOL;
    if (!strcmp(s, "str") || !strcmp(s, "lerfu")) return JBO_VAL_STR;
    if (!strcmp(s, "ptr"))  return JBO_VAL_PTR;
    return JBO_VAL_I64;
}

static void skip_ws(const char **p) {
    while (**p && isspace((unsigned char)**p)) ++(*p);
}

static const char *lower_expr(JboVmModule *m, BuildFunc *f, const char **p, int is_top);

static int is_ident_char(char c) {
    return isalnum((unsigned char)c) || c == '_' || c == '.';
}

static int lower_word_params(BuildFunc *f, char *header) {
    char *name = strtok(header, " \t");
    char *token = strtok(NULL, " \t");
    if (!name || strlen(name) >= sizeof f->name || !token || strcmp(token, "sepi"))
        return 0;
    snprintf(f->name, sizeof f->name, "%s", name);
    token = strtok(NULL, " \t");
    while (token && strcmp(token, "jalge")) {
        const char *end = token;
        while (is_ident_char(*end)) ++end;
        if (*end || strlen(token) >= sizeof f->locals[0].name ||
            find_or_add_local(f, token, 0) >= 0 ||
            find_or_add_local(f, token, 1) < 0)
            return 0;
        ++f->nargs;
        token = strtok(NULL, " \t");
        if (token && !strcmp(token, "du")) {
            if (!strtok(NULL, " \t")) return 0;
            token = strtok(NULL, " \t");
        }
        if (token && (!strcmp(token, "e") || !strcmp(token, "je"))) {
            token = strtok(NULL, " \t");
            if (!token || !strcmp(token, "jalge")) return 0;
        } else {
            break;
        }
    }
    if (!token || strcmp(token, "jalge") || !strtok(NULL, " \t"))
        return 0;
    token = strtok(NULL, " \t");
    return token && !strcmp(token, "gasnu") && !strtok(NULL, " \t");
}

static const char *lower_primary(JboVmModule *m, BuildFunc *f, const char **p, int is_top) {
    skip_ws(p);
    if (**p == '(') {
        ++(*p);
        const char *e = lower_expr(m, f, p, is_top);
        if (e) return e;
        skip_ws(p);
        if (**p != ')') return "expected ')'";
        ++(*p);
        return NULL;
    }
    if (**p == '"') {
        ++(*p);
        const char *start = *p;
        while (**p && **p != '"') {
            if (**p == '\\' && (*p)[1]) { ++(*p); }
            ++(*p);
        }
        if (**p != '"') return "unterminated string";
        size_t raw_len = (size_t)(*p - start);
        char *buf = malloc(raw_len + 1);
        if (!buf) return "out of memory";
        size_t out_len = 0;
        for (size_t i = 0; i < raw_len; ++i) {
            if (start[i] == '\\' && i + 1 < raw_len) {
                ++i;
                switch (start[i]) {
                case 'n': buf[out_len++] = '\n'; break;
                case 'r': buf[out_len++] = '\r'; break;
                case 't': buf[out_len++] = '\t'; break;
                case '0': buf[out_len++] = '\0'; break;
                case '"': buf[out_len++] = '"'; break;
                case '\\': buf[out_len++] = '\\'; break;
                default: buf[out_len++] = start[i]; break;
                }
            } else {
                buf[out_len++] = start[i];
            }
        }
        buf[out_len] = 0;
        if (!grow_array((void **)&m->strs, &m->cap_strs, m->nstrs + 1, sizeof *m->strs, 64)) { free(buf); return "out of memory"; }
        m->strs[m->nstrs++] = buf;
        ++(*p);
        int ci = add_const(m, jbo_val_str(buf));
        if (ci < 0 || !emit(f, VM_PUSH_CONST, ci)) return "bytecode overflow";
        return NULL;
    }
    if (isdigit((unsigned char)**p) || (**p == '-' && isdigit((unsigned char)(*p)[1]))) {
        char *end = NULL;
        const char *s = *p;
        int is_f = 0;
        if (*s == '-') ++s;
        while (isdigit((unsigned char)*s)) ++s;
        if (*s == '.') is_f = 1;
        if (is_f) {
            double d = strtod(*p, &end);
            *p = end;
            int ci = add_const(m, jbo_val_f64(d));
            if (ci < 0 || !emit(f, VM_PUSH_CONST, ci)) return "bytecode overflow";
        } else {
            long long v = strtoll(*p, &end, 10);
            *p = end;
            int ci = add_const(m, jbo_val_i64((int64_t)v));
            if (ci < 0 || !emit(f, VM_PUSH_CONST, ci)) return "bytecode overflow";
        }
        return NULL;
    }
    if (!is_ident_char(**p)) return "unexpected token in expression";
    char id[64]; size_t n = 0;
    while (is_ident_char(**p) && n + 1 < sizeof id) id[n++] = *(*p)++;
    id[n] = 0;
    if (!strcmp(id, "null")) {
        int ci = add_const(m, jbo_val_c_ptr(NULL));
        if (ci < 0 || !emit(f, VM_PUSH_CONST, ci)) return "bytecode overflow";
        return NULL;
    }
    if (!strcmp(id, "true")) {
        int ci = add_const(m, jbo_val_bool(1));
        if (ci < 0 || !emit(f, VM_PUSH_CONST, ci)) return "bytecode overflow";
        return NULL;
    }
    if (!strcmp(id, "false")) {
        int ci = add_const(m, jbo_val_bool(0));
        if (ci < 0 || !emit(f, VM_PUSH_CONST, ci)) return "bytecode overflow";
        return NULL;
    }
    if (!strcmp(id, "gasnu")) {
        skip_ws(p);
        char mname[64]; size_t mlen = 0;
        while (is_ident_char(**p) && mlen + 1 < sizeof mname) mname[mlen++] = *(*p)++;
        mname[mlen] = 0;
        skip_ws(p);
        if (!strcmp(mname, ".len") && !strncmp(*p, "fi", 2) && isspace((unsigned char)(*p)[2])) {
            *p += 2;
            skip_ws(p);
            const char *e = lower_primary(m, f, p, is_top);
            if (e) return e;
            int bi = find_bind(m, "strlen");
            if (bi < 0) return "gasnu .len requires strlen binding";
            if (!emit(f, VM_FFI_CALL, bi)) return "bytecode overflow";
            return NULL;
        }
        if (!strcmp(mname, ".at") && !strncmp(*p, "be", 2) && isspace((unsigned char)(*p)[2])) {
            *p += 2;
            skip_ws(p);
            const char *idx_start = *p;
            /* Find 'fi ' delimiter so lower_expr parses only the index expression */
            const char *fi_pos = strstr(idx_start, " fi ");
            if (!fi_pos) return "expected 'fi' in gasnu .at";
            char idx_buf[256];
            size_t ilen = (size_t)(fi_pos - idx_start);
            if (ilen >= sizeof idx_buf) return "gasnu .at index too long";
            memcpy(idx_buf, idx_start, ilen);
            idx_buf[ilen] = 0;
            *p = fi_pos + 4;
            skip_ws(p);
            const char *e = lower_primary(m, f, p, is_top);
            if (e) return e;
            const char *ip = idx_buf;
            e = lower_expr(m, f, &ip, is_top);
            if (e) return e;
            if (!emit(f, VM_MEM_READ, JBO_VAL_U8)) return "bytecode overflow";
            return NULL;
        }
        return "unsupported gasnu method";
    }
    if (!strcmp(id, "minde")) {
        skip_ws(p);
        char fname[64]; size_t flen = 0;
        while (is_ident_char(**p) && flen + 1 < sizeof fname) fname[flen++] = *(*p)++;
        fname[flen] = 0;
        if (!flen) return "expected function name after minde";
        skip_ws(p);
        if (!strncmp(*p, "be", 2) && (isspace((unsigned char)(*p)[2]) || (*p)[2] == 0)) {
            *p += 2;
            skip_ws(p);
            for (;;) {
                if (!strncmp(*p, "fanmo minde", 11) && (!(*p)[11] || !is_ident_char((*p)[11]))) break;
                const char *e = lower_expr(m, f, p, is_top);
                if (e) return e;
                skip_ws(p);
                if (**p == ',') { ++(*p); skip_ws(p); continue; }
                if (!strncmp(*p, "fanmo minde", 11) && (!(*p)[11] || !is_ident_char((*p)[11]))) break;
                return "expected ',' or 'fanmo minde'";
            }
        }
        if (strncmp(*p, "fanmo minde", 11) != 0) return "expected 'fanmo minde'";
        *p += 11;
        int bi = find_bind(m, fname);
        if (bi >= 0) {
            if (!emit(f, VM_FFI_CALL, bi)) return "bytecode overflow";
            return NULL;
        }
        int fi = find_func(m, fname, f->namespace);
        if (fi < 0 && *f->namespace) fi = find_func(m, fname, "");
        if (fi >= 0) {
            if (!emit(f, VM_CALL, fi)) return "bytecode overflow";
            return NULL;
        }
        return "unknown function";
    }
    skip_ws(p);
    char namespace[64] = {0};
    /* Support two-token namespace-qualified calls: .ns .func(...) */
    if (id[0] == '.' && **p == '.') {
        size_t mlen = 0;
        char member[64];
        while (is_ident_char(**p) && mlen + 1 < sizeof member) member[mlen++] = *(*p)++;
        member[mlen] = 0;
        skip_ws(p);
        if (**p == '(' && mlen > 0) {
            memcpy(namespace, id, sizeof namespace);
            snprintf(id, sizeof id, "%s", member);
        } else {
            return "expected '(' after namespace-qualified function";
        }
    }
    if (**p == '(') {
        ++(*p);
        skip_ws(p);
        size_t nargs = 0;
        if (**p != ')') {
            for (;;) {
                const char *e = lower_expr(m, f, p, is_top);
                if (e) return e;
                ++nargs;
                skip_ws(p);
                if (**p == ',') { ++(*p); continue; }
                if (**p == ')') break;
                return "expected ',' or ')'";
            }
        }
        ++(*p);
        if (!strcmp(id, "ffi_alloc")) {
            if (nargs != 1) return "ffi_alloc expects 1 argument";
            if (!emit(f, VM_ALLOC, 0)) return "bytecode overflow";
            return NULL;
        }
        if (!strcmp(id, "ffi_free")) {
            if (nargs != 1) return "ffi_free expects 1 argument";
            if (!emit(f, VM_FREE, 0)) return "bytecode overflow";
            return NULL;
        }
        if (!strcmp(id, "ffi_read_i32")) {
            if (nargs != 2) return "ffi_read_i32 expects 2 arguments";
            if (!emit(f, VM_MEM_READ, JBO_VAL_I32)) return "bytecode overflow";
            return NULL;
        }
        if (!strcmp(id, "ffi_write_i32")) {
            if (nargs != 3) return "ffi_write_i32 expects 3 arguments";
            if (!emit(f, VM_MEM_WRITE, JBO_VAL_I32)) return "bytecode overflow";
            return NULL;
        }
        if (!strcmp(id, "ffi_read_f32")) {
            if (nargs != 2) return "ffi_read_f32 expects 2 arguments";
            if (!emit(f, VM_MEM_READ, JBO_VAL_F32)) return "bytecode overflow";
            return NULL;
        }
        if (!strcmp(id, "ffi_write_f32")) {
            if (nargs != 3) return "ffi_write_f32 expects 3 arguments";
            if (!emit(f, VM_MEM_WRITE, JBO_VAL_F32)) return "bytecode overflow";
            return NULL;
        }
        if (!strcmp(id, "ffi_write_str")) {
            if (nargs != 3) return "ffi_write_str expects 3 arguments";
            if (!emit(f, VM_MEM_WRITE, JBO_VAL_STR)) return "bytecode overflow";
            return NULL;
        }
        if (!strcmp(id, "ffi_read_ptr")) {
            if (nargs != 2) return "ffi_read_ptr expects 2 arguments";
            if (!emit(f, VM_MEM_READ, JBO_VAL_PTR)) return "bytecode overflow";
            return NULL;
        }
        if (!strcmp(id, "ffi_write_ptr")) {
            if (nargs != 3) return "ffi_write_ptr expects 3 arguments";
            if (!emit(f, VM_MEM_WRITE, JBO_VAL_PTR)) return "bytecode overflow";
            return NULL;
        }
        if (!strcmp(id, "ffi_read_u8")) {
            if (nargs != 2) return "ffi_read_u8 expects 2 arguments";
            if (!emit(f, VM_MEM_READ, JBO_VAL_U8)) return "bytecode overflow";
            return NULL;
        }
        if (!strcmp(id, "ffi_write_u8")) {
            if (nargs != 3) return "ffi_write_u8 expects 3 arguments";
            if (!emit(f, VM_MEM_WRITE, JBO_VAL_U8)) return "bytecode overflow";
            return NULL;
        }
        if (!strcmp(id, "ffi_read_f64")) {
            if (nargs != 2) return "ffi_read_f64 expects 2 arguments";
            if (!emit(f, VM_MEM_READ, JBO_VAL_F64)) return "bytecode overflow";
            return NULL;
        }
        if (!strcmp(id, "ffi_write_f64")) {
            if (nargs != 3) return "ffi_write_f64 expects 3 arguments";
            if (!emit(f, VM_MEM_WRITE, JBO_VAL_F64)) return "bytecode overflow";
            return NULL;
        }
        int bi = find_bind(m, id);
        if (bi >= 0) {
            if (!emit(f, VM_FFI_CALL, bi)) return "bytecode overflow";
            return NULL;
        }
        int fi = find_func(m, id, *namespace ? namespace : f->namespace);
        if (fi < 0 && !*namespace && *f->namespace) fi = find_func(m, id, "");
        if (fi >= 0) {
            if (!emit(f, VM_CALL, fi)) return "bytecode overflow";
            return NULL;
        }
        return "unknown function";
    }
    if (!is_top) {
        int li = find_or_add_local(f, id, 0);
        if (li >= 0) {
            if (!emit(f, VM_LOAD, li)) return "bytecode overflow";
            skip_ws(p);
            if (**p == '[') {
                ++(*p);
                int ai = find_array(m, id);
                JboValueKind ek = ai >= 0 ? m->arrays[ai].elem_kind : JBO_VAL_U8;
                int64_t es = ai >= 0 ? m->arrays[ai].elem_size : 1;
                const char *e = lower_expr(m, f, p, is_top);
                if (e) return e;
                skip_ws(p);
                if (**p != ']') return "expected ']'";
                ++(*p);
                if (es != 1) {
                    int cs = add_const(m, jbo_val_i64(es));
                    if (cs < 0 || !emit(f, VM_PUSH_CONST, cs) || !emit(f, VM_MUL, 0)) return "bytecode overflow";
                }
                if (!emit(f, VM_MEM_READ, ek)) return "bytecode overflow";
            }
            return NULL;
        }
    }
    int gi = find_or_add_global(m, id, 0);
    if (gi >= 0) {
        if (!emit(f, VM_LOAD_G, gi)) return "bytecode overflow";
        skip_ws(p);
        if (**p == '[') {
            ++(*p);
            int ai = find_array(m, id);
            JboValueKind ek = ai >= 0 ? m->arrays[ai].elem_kind : JBO_VAL_U8;
            int64_t es = ai >= 0 ? m->arrays[ai].elem_size : 1;
            const char *e = lower_expr(m, f, p, is_top);
            if (e) return e;
            skip_ws(p);
            if (**p != ']') return "expected ']'";
            ++(*p);
            if (es != 1) {
                int cs = add_const(m, jbo_val_i64(es));
                if (cs < 0 || !emit(f, VM_PUSH_CONST, cs) || !emit(f, VM_MUL, 0)) return "bytecode overflow";
            }
            if (!emit(f, VM_MEM_READ, ek)) return "bytecode overflow";
        }
        return NULL;
    }
    return "unknown variable";
}

static const char *lower_mul(JboVmModule *m, BuildFunc *f, const char **p, int is_top) {
    const char *e = lower_primary(m, f, p, is_top);
    if (e) return e;
    for (;;) {
        skip_ws(p);
        char op = **p;
        if (op != '*' && op != '/' && op != '%') break;
        ++(*p);
        e = lower_primary(m, f, p, is_top);
        if (e) return e;
        uint8_t vm_op = op == '*' ? VM_MUL : op == '/' ? VM_DIV : VM_MOD;
        if (!emit(f, vm_op, 0)) return "bytecode overflow";
    }
    return NULL;
}

static const char *lower_add(JboVmModule *m, BuildFunc *f, const char **p, int is_top) {
    const char *e = lower_mul(m, f, p, is_top);
    if (e) return e;
    for (;;) {
        skip_ws(p);
        char op = **p;
        if (op != '+' && op != '-') break;
        ++(*p);
        e = lower_mul(m, f, p, is_top);
        if (e) return e;
        if (!emit(f, op == '+' ? VM_ADD : VM_SUB, 0)) return "bytecode overflow";
    }
    return NULL;
}

static const char *lower_cmp(JboVmModule *m, BuildFunc *f, const char **p, int is_top) {
    const char *e = lower_add(m, f, p, is_top);
    if (e) return e;
    for (;;) {
        skip_ws(p);
        uint8_t vm_op = 0;
        if (!strncmp(*p, "==", 2)) { vm_op = VM_EQ; *p += 2; }
        else if (!strncmp(*p, "!=", 2)) { vm_op = VM_NE; *p += 2; }
        else if (!strncmp(*p, "<=", 2)) { vm_op = VM_LE; *p += 2; }
        else if (!strncmp(*p, ">=", 2)) { vm_op = VM_GE; *p += 2; }
        else if (**p == '<') { vm_op = VM_LT; ++(*p); }
        else if (**p == '>') { vm_op = VM_GT; ++(*p); }
        else break;
        e = lower_add(m, f, p, is_top);
        if (e) return e;
        if (!emit(f, vm_op, 0)) return "bytecode overflow";
    }
    return NULL;
}

static const char *lower_and(JboVmModule *m, BuildFunc *f, const char **p, int is_top) {
    const char *e = lower_cmp(m, f, p, is_top);
    if (e) return e;
    for (;;) {
        skip_ws(p);
        if (strncmp(*p, "&&", 2) != 0) break;
        *p += 2;
        size_t jz_pc = f->ncode;
        if (!emit(f, VM_JZ, 0)) return "bytecode overflow";
        e = lower_cmp(m, f, p, is_top);
        if (e) return e;
        size_t jz2_pc = f->ncode;
        if (!emit(f, VM_JZ, 0)) return "bytecode overflow";
        int c1 = add_const(m, jbo_val_i64(1));
        int c0 = add_const(m, jbo_val_i64(0));
        if (c1 < 0 || c0 < 0 || !emit(f, VM_PUSH_CONST, c1)) return "bytecode overflow";
        size_t jmp_pc = f->ncode;
        if (!emit(f, VM_JMP, 0)) return "bytecode overflow";
        size_t false_pc = f->ncode;
        if (!emit(f, VM_PUSH_CONST, c0)) return "bytecode overflow";
        f->insns[jz_pc].a = (int32_t)false_pc;
        f->insns[jz2_pc].a = (int32_t)false_pc;
        f->insns[jmp_pc].a = (int32_t)f->ncode;
    }
    return NULL;
}

static const char *lower_expr(JboVmModule *m, BuildFunc *f, const char **p, int is_top) {
    const char *e = lower_and(m, f, p, is_top);
    if (e) return e;
    for (;;) {
        skip_ws(p);
        if (strncmp(*p, "||", 2) != 0) break;
        *p += 2;
        size_t jnz_pc = f->ncode;
        if (!emit(f, VM_JNZ, 0)) return "bytecode overflow";
        e = lower_and(m, f, p, is_top);
        if (e) return e;
        size_t jnz2_pc = f->ncode;
        if (!emit(f, VM_JNZ, 0)) return "bytecode overflow";
        int c0 = add_const(m, jbo_val_i64(0));
        int c1 = add_const(m, jbo_val_i64(1));
        if (c0 < 0 || c1 < 0 || !emit(f, VM_PUSH_CONST, c0)) return "bytecode overflow";
        size_t jmp_pc = f->ncode;
        if (!emit(f, VM_JMP, 0)) return "bytecode overflow";
        size_t true_pc = f->ncode;
        if (!emit(f, VM_PUSH_CONST, c1)) return "bytecode overflow";
        f->insns[jnz_pc].a = (int32_t)true_pc;
        f->insns[jnz2_pc].a = (int32_t)true_pc;
        f->insns[jmp_pc].a = (int32_t)f->ncode;
    }
    return NULL;
}

static const char *lower_stmt(JboVmModule *m, BuildFunc *f, const char *line, int is_top) {
    const char *p = line;
    skip_ws(&p);
    if (!*p || *p == '#') return NULL;
    if (!strncmp(p, "cusku ", 6)) {
        p += 6;
        const char *e = lower_expr(m, f, &p, is_top);
        if (e) return e;
        if (!emit(f, VM_PRINT, 0)) return "bytecode overflow";
        return NULL;
    }
    if (!strncmp(p, "xruti", 5) && (!p[5] || isspace((unsigned char)p[5]))) {
        p += 5;
        skip_ws(&p);
        if (*p && strcmp(p, "noda")) {
            const char *e = lower_expr(m, f, &p, is_top);
            if (e) return e;
        }
        if (!emit(f, VM_RET, 0)) return "bytecode overflow";
        return NULL;
    }
    /* Array declaration: cnino liste <name> vasru <n> <type> */
    if (!strncmp(p, "cnino liste ", 12)) {
        char aname[64], atype[64];
        long long acount = 0;
        if (sscanf(p + 12, "%63s vasru %lld %63s", aname, &acount, atype) == 3 && acount > 0) {
            JboValueKind ek = parse_kind(atype);
            int64_t es = elem_size_of(ek);
            int c_bytes = add_const(m, jbo_val_i64((int64_t)acount * es));
            if (c_bytes < 0 || !emit(f, VM_PUSH_CONST, c_bytes) || !emit(f, VM_ALLOC, 0))
                return "bytecode overflow";
            if (is_top) {
                int gi = find_or_add_global(m, aname, 1);
                if (gi < 0 || !emit(f, VM_STORE_G, gi)) return "bytecode overflow";
            } else {
                int li = find_or_add_local(f, aname, 1);
                if (li < 0 || !emit(f, VM_STORE, li)) return "bytecode overflow";
            }
            if (!grow_array((void **)&m->arrays, &m->cap_arrays, m->narrays + 1, sizeof *m->arrays, 16))
                return "out of memory";
            snprintf(m->arrays[m->narrays].name, sizeof m->arrays[0].name, "%s", aname);
            m->arrays[m->narrays].elem_kind = ek;
            m->arrays[m->narrays].elem_size = es;
            ++m->narrays;
            return NULL;
        }
    }
    /* Struct instantiation: cnino .<struct_name> <var_name> */
    if (!strncmp(p, "cnino ", 6)) {
        char sname[64], vname[64];
        if (sscanf(p + 6, "%63s %63s", sname, vname) == 2 && sname[0] == '.') {
            if (!strcmp(sname, ".lerfu")) {
                int ce = add_const(m, jbo_val_str(""));
                int vi = is_top ? find_or_add_global(m, vname, 1) : find_or_add_local(f, vname, 1);
                if (ce < 0 || vi < 0 || !emit(f, VM_PUSH_CONST, ce) ||
                    !emit(f, is_top ? VM_STORE_G : VM_STORE, vi))
                    return "bytecode overflow";
                return NULL;
            }
            int si = -1;
            for (size_t i = 0; i < m->nstructs; ++i) {
                if (!strcmp(m->structs[i].name, sname)) { si = (int)i; break; }
            }
            if (si < 0) return "unknown struct type";
            int c0 = add_const(m, jbo_val_i64(0));
            if (c0 < 0) return "bytecode overflow";
            int vi = is_top ? find_or_add_global(m, vname, 1) : find_or_add_local(f, vname, 1);
            if (vi < 0 || !emit(f, VM_PUSH_CONST, c0) ||
                !emit(f, is_top ? VM_STORE_G : VM_STORE, vi))
                return "bytecode overflow";
            const JboVmStruct *st = &m->structs[si];
            for (size_t fi = 0; fi < st->nfields; ++fi) {
                char fkey[130];
                const char *fn = st->field_names[fi];
                if (fn[0] == '.')
                    snprintf(fkey, sizeof fkey, "%s%s", vname, fn);
                else
                    snprintf(fkey, sizeof fkey, "%s.%s", vname, fn);
                if (strlen(fkey) >= sizeof m->globals[0].name) return "struct field symbol too long";
                int fvi = is_top ? find_or_add_global(m, fkey, 1) : find_or_add_local(f, fkey, 1);
                if (fvi < 0 || !emit(f, VM_PUSH_CONST, c0) ||
                    !emit(f, is_top ? VM_STORE_G : VM_STORE, fvi))
                    return "bytecode overflow";
            }
            return NULL;
        }
    }
    /* Check indexed assignment: ident[idx] = expr */
    const char *eq = strchr(p, '=');
    if (eq && eq[1] != '=' && (eq == p || (eq[-1] != '!' && eq[-1] != '<' && eq[-1] != '>'))) {
        const char *lb = memchr(p, '[', (size_t)(eq - p));
        if (lb && lb > p) {
            char aname[64]; size_t an = 0;
            const char *q = p;
            while (q < lb && is_ident_char(*q) && an + 1 < sizeof aname) aname[an++] = *q++;
            aname[an] = 0;
            while (q < lb && isspace((unsigned char)*q)) ++q;
            if (q == lb && an > 0) {
                int is_loc = 0, slot = -1;
                if (!is_top) { slot = find_or_add_local(f, aname, 0); if (slot >= 0) is_loc = 1; }
                if (slot < 0) slot = find_or_add_global(m, aname, 0);
                if (slot >= 0) {
                    int ai = find_array(m, aname);
                    JboValueKind ek = ai >= 0 ? m->arrays[ai].elem_kind : JBO_VAL_U8;
                    int64_t es = ai >= 0 ? m->arrays[ai].elem_size : 1;
                    if (!emit(f, is_loc ? VM_LOAD : VM_LOAD_G, slot)) return "bytecode overflow";
                    const char *ip = lb + 1;
                    const char *e = lower_expr(m, f, &ip, is_top);
                    if (e) return e;
                    skip_ws(&ip);
                    if (*ip != ']') return "expected ']'";
                    ++ip;
                    skip_ws(&ip);
                    if (ip != eq) return "expected '=' after ']'";
                    if (es != 1) {
                        int cs = add_const(m, jbo_val_i64(es));
                        if (cs < 0 || !emit(f, VM_PUSH_CONST, cs) || !emit(f, VM_MUL, 0)) return "bytecode overflow";
                    }
                    const char *vp = eq + 1;
                    e = lower_expr(m, f, &vp, is_top);
                    if (e) return e;
                    if (!emit(f, VM_MEM_WRITE, ek)) return "bytecode overflow";
                    return NULL;
                }
            }
        }
    }
    /* Check assignment: ident = expr */
    if (eq && eq[1] != '=' && (eq == p || (eq[-1] != '!' && eq[-1] != '<' && eq[-1] != '>'))) {
        char lhs[64]; size_t n = 0;
        const char *q = p;
        while (q < eq && is_ident_char(*q) && n + 1 < sizeof lhs) lhs[n++] = *q++;
        lhs[n] = 0;
        while (q < eq && isspace((unsigned char)*q)) ++q;
        if (q == eq && n > 0) {
            p = eq + 1;
            const char *e = lower_expr(m, f, &p, is_top);
            if (e) return e;
            if (is_top) {
                int gi = find_or_add_global(m, lhs, 1);
                if (gi < 0 || !emit(f, VM_STORE_G, gi)) return "bytecode overflow";
            } else {
                int li = find_or_add_local(f, lhs, 1);
                if (li < 0 || !emit(f, VM_STORE, li)) return "bytecode overflow";
            }
            return NULL;
        }
    }
    /* Expression statement (e.g. FFI call) */
    const char *e = lower_expr(m, f, &p, is_top);
    if (e) return e;
    /* If it's a non-void call, we can leave stack clean or let VM_RET handle it;
     * for void FFI calls, nothing is pushed. */
    return NULL;
}

const char *jbo_vm_compile(const char *source, JboVmModule **out_mod) {
    JboVmModule *m = calloc(1, sizeof *m);
    if (!m) return "out of memory";
    /* Reserve func 0 for top-level entry */
    if (!grow_array((void **)&m->bfuncs, &m->cap_funcs, 1, sizeof *m->bfuncs, 32)) {
        free(m); return "out of memory";
    }
    memset(&m->bfuncs[0], 0, sizeof *m->bfuncs);
    snprintf(m->bfuncs[0].name, sizeof m->bfuncs[0].name, "__entry");
    m->nfuncs = 1;
    BuildFunc *cur = &m->bfuncs[0];
    int in_fn = 0;
    int in_struct = 0;
    char cur_ns[64] = {0};
    struct { int kind; size_t start_pc, jz_pc; int var_idx; int is_top; } cf[64];
    size_t ncf = 0;

    char *copy = malloc(strlen(source) + 1);
    if (!copy) { free(m); return "out of memory"; }
    strcpy(copy, source);

    size_t line_no = 0;
    char *line = copy;
    while (line && *line) {
        ++line_no;
        char *nl = strchr(line, '\n');
        if (nl) *nl = 0;
        strip_inline_comment(line);
        while (*line && isspace((unsigned char)*line)) ++line;
        size_t len = strlen(line);
        while (len && (line[len - 1] == '\r' || isspace((unsigned char)line[len - 1]))) line[--len] = 0;
        if (len && line[len - 1] == '.') line[--len] = 0;
        while (len && isspace((unsigned char)line[len - 1])) line[--len] = 0;

        if (!*line) {
            line = nl ? nl + 1 : NULL;
            continue;
        }
        if (!strncmp(line, "stura ", 6)) {
            if (in_struct || in_fn) {
                snprintf(m->err, sizeof m->err, "line %zu: invalid stura", line_no);
                goto fail;
            }
            if (!grow_array((void **)&m->structs, &m->cap_structs, m->nstructs + 1, sizeof *m->structs, 16)) {
                snprintf(m->err, sizeof m->err, "line %zu: out of memory", line_no);
                goto fail;
            }
            char sname[64];
            if (sscanf(line + 6, "%63s", sname) != 1) {
                snprintf(m->err, sizeof m->err, "line %zu: invalid stura name", line_no);
                goto fail;
            }
            JboVmStruct *st = &m->structs[m->nstructs];
            memset(st, 0, sizeof *st);
            st->name = dup_str(m, sname);
            in_struct = 1;
        } else if (!strcmp(line, "fanmo stura")) {
            if (!in_struct) { snprintf(m->err, sizeof m->err, "line %zu: unmatched fanmo stura", line_no); goto fail; }
            ++m->nstructs;
            in_struct = 0;
        } else if (in_struct) {
            if (!strncmp(line, "ckaji ", 6)) {
                char fname[64], ftype[64];
                JboVmStruct *st = &m->structs[m->nstructs];
                if (st->nfields < 8 && sscanf(line + 6, "%63s klesi du %63s", fname, ftype) == 2) {
                    st->field_names[st->nfields] = dup_str(m, fname);
                    st->field_types[st->nfields] = parse_kind(ftype);
                    ++st->nfields;
                }
            }
        } else if (!strcmp(line, "girzu")) {
            cur_ns[0] = 0;
            m->bfuncs[0].namespace[0] = 0;
        } else if (!strncmp(line, "girzu ", 6)) {
            char extra;
            if (sscanf(line + 6, "%63s %c", cur_ns, &extra) != 1) {
                snprintf(m->err, sizeof m->err, "line %zu: unsupported girzu namespace", line_no);
                goto fail;
            }
            memcpy(m->bfuncs[0].namespace, cur_ns, sizeof cur_ns);
        } else if (!strncmp(line, "pilno ", 6)) {
            /* namespace import directive; accepted as no-op during single-unit lowering */
        } else if (!strncmp(line, "cpacu_sorcu ", 12)) {
            char alias[64], path[256];
            if (sscanf(line + 12, "%63s \"%255[^\"]\"", alias, path) != 2) {
                snprintf(m->err, sizeof m->err, "invalid cpacu_sorcu");
                goto fail;
            }
            if (!grow_array((void **)&m->libs, &m->cap_libs, m->nlibs + 1, sizeof *m->libs, 16)) {
                snprintf(m->err, sizeof m->err, "out of memory"); goto fail;
            }
            m->libs[m->nlibs].alias = dup_str(m, alias);
            m->libs[m->nlibs].path = dup_str(m, path);
            ++m->nlibs;
        } else if (!strncmp(line, "bartu_fancu ", 12)) {
            if (!grow_array((void **)&m->binds, &m->cap_binds, m->nbinds + 1, sizeof *m->binds, 64)) {
                snprintf(m->err, sizeof m->err, "out of memory"); goto fail;
            }
            JboVmBind *b = &m->binds[m->nbinds++];
            memset(b, 0, sizeof *b);
            char lib[64], sym[128], rest[256] = {0};
            if (sscanf(line + 12, "%63s %127s %255[^\n]", lib, sym, rest) < 2) {
                snprintf(m->err, sizeof m->err, "invalid bartu_fancu");
                goto fail;
            }
            b->alias = dup_str(m, sym);
            b->lib = dup_str(m, lib);
            b->symbol = dup_str(m, sym);
            b->ret = JBO_VAL_VOID;
            char *arrow = strstr(rest, "->");
            if (arrow) {
                *arrow = 0;
                char rtype[64];
                if (sscanf(arrow + 2, "%63s", rtype) == 1) b->ret = parse_kind(rtype);
            }
            char *tok = strtok(rest, " \t");
            while (tok && b->nargs < 8) {
                b->args[b->nargs++] = parse_kind(tok);
                tok = strtok(NULL, " \t");
            }
        } else if (!strncmp(line, "fancu ", 6)) {
            if (in_fn) { snprintf(m->err, sizeof m->err, "invalid fancu"); goto fail; }
            if (!grow_array((void **)&m->bfuncs, &m->cap_funcs, m->nfuncs + 1, sizeof *m->bfuncs, 32)) {
                snprintf(m->err, sizeof m->err, "out of memory"); goto fail;
            }
            cur = &m->bfuncs[m->nfuncs++];
            memset(cur, 0, sizeof *cur);
            memcpy(cur->namespace, cur_ns, sizeof cur_ns);
            char *lp = strchr(line + 6, '(');
            char *rp = lp ? strchr(lp, ')') : NULL;
            if (!lp) {
                if (!lower_word_params(cur, line + 6)) {
                    snprintf(m->err, sizeof m->err, "line %zu: invalid fancu signature", line_no);
                    goto fail;
                }
                in_fn = 1;
                line = nl ? nl + 1 : NULL;
                continue;
            }
            if (!rp) { snprintf(m->err, sizeof m->err, "line %zu: invalid fancu signature", line_no); goto fail; }
            *lp = 0; *rp = 0;
            sscanf(line + 6, "%63s", cur->name);
            char *tok = strtok(lp + 1, ", \t");
            while (tok) {
                char *colon = strchr(tok, ':');
                if (colon) *colon = 0;
                if (*tok && strcmp(tok, "i8") && strcmp(tok, "i16") && strcmp(tok, "i32") &&
                    strcmp(tok, "i64") && strcmp(tok, "u8") && strcmp(tok, "u16") &&
                    strcmp(tok, "u32") && strcmp(tok, "u64") && strcmp(tok, "f32") &&
                    strcmp(tok, "f64") && strcmp(tok, "ptr") && strcmp(tok, "str") &&
                    strcmp(tok, "bool") && strcmp(tok, "namcu")) {
                    if (find_or_add_local(cur, tok, 1) < 0) {
                        snprintf(m->err, sizeof m->err, "out of memory"); goto fail;
                    }
                    ++cur->nargs;
                }
                tok = strtok(NULL, ", \t");
            }
            in_fn = 1;
        } else if (!strcmp(line, "fanmo fancu")) {
            if (!in_fn) { snprintf(m->err, sizeof m->err, "line %zu: unmatched fanmo fancu", line_no); goto fail; }
            if ((cur->ncode == 0 || cur->insns[cur->ncode - 1].op != VM_RET) &&
                !emit(cur, VM_RET, 0)) {
                snprintf(m->err, sizeof m->err, "line %zu: bytecode overflow", line_no);
                goto fail;
            }
            cur = &m->bfuncs[0];
            in_fn = 0;
        } else if (!strncmp(line, "ganai ", 6)) {
            if (ncf >= 32) { snprintf(m->err, sizeof m->err, "line %zu: control flow too deep", line_no); goto fail; }
            char *gi = strstr(line + 6, " gi");
            if (gi && (gi[3] == 0 || isspace((unsigned char)gi[3]))) *gi = 0;
            const char *p = line + 6;
            const char *e = lower_expr(m, cur, &p, !in_fn);
            if (e) { snprintf(m->err, sizeof m->err, "line %zu: %s", line_no, e); goto fail; }
            cf[ncf].kind = 0;
            cf[ncf].jz_pc = cur->ncode;
            ++ncf;
            if (!emit(cur, VM_JZ, 0)) { snprintf(m->err, sizeof m->err, "bytecode overflow"); goto fail; }
        } else if (!strcmp(line, "nago")) {
            if (!ncf || cf[ncf - 1].kind != 0) { snprintf(m->err, sizeof m->err, "unmatched nago"); goto fail; }
            size_t jmp_pc = cur->ncode;
            if (!emit(cur, VM_JMP, 0)) { snprintf(m->err, sizeof m->err, "bytecode overflow"); goto fail; }
            cur->insns[cf[ncf - 1].jz_pc].a = (int32_t)cur->ncode;
            cf[ncf - 1].jz_pc = jmp_pc;
        } else if (!strcmp(line, "fanmo ganai")) {
            if (!ncf || cf[ncf - 1].kind != 0) { snprintf(m->err, sizeof m->err, "unmatched fanmo ganai"); goto fail; }
            --ncf;
            cur->insns[cf[ncf].jz_pc].a = (int32_t)cur->ncode;
        } else if (!strncmp(line, "cabna ", 6)) {
            if (ncf >= 32) { snprintf(m->err, sizeof m->err, "control flow too deep"); goto fail; }
            char *gas = strstr(line + 6, " gasnu");
            if (gas) *gas = 0;
            cf[ncf].kind = 1;
            cf[ncf].start_pc = cur->ncode;
            const char *p = line + 6;
            const char *e = lower_expr(m, cur, &p, !in_fn);
            if (e) { snprintf(m->err, sizeof m->err, "%s", e); goto fail; }
            cf[ncf].jz_pc = cur->ncode;
            ++ncf;
            if (!emit(cur, VM_JZ, 0)) { snprintf(m->err, sizeof m->err, "bytecode overflow"); goto fail; }
        } else if (!strcmp(line, "fanmo cabna")) {
            if (!ncf || cf[ncf - 1].kind != 1) { snprintf(m->err, sizeof m->err, "unmatched fanmo cabna"); goto fail; }
            --ncf;
            if (!emit(cur, VM_JMP, (int32_t)cf[ncf].start_pc)) { snprintf(m->err, sizeof m->err, "bytecode overflow"); goto fail; }
            cur->insns[cf[ncf].jz_pc].a = (int32_t)cur->ncode;
        } else if (!strncmp(line, "ro ", 3)) {
            if (ncf >= 32) { snprintf(m->err, sizeof m->err, "control flow too deep"); goto fail; }
            char var[64];
            long long start_v = 0, end_v = 0;
            if (sscanf(line + 3, "%63s %lld %lld", var, &start_v, &end_v) != 3) {
                snprintf(m->err, sizeof m->err, "invalid ro loop (expected ro VAR START END gasnu)");
                goto fail;
            }
            int is_top = !in_fn;
            int vi = is_top ? find_or_add_global(m, var, 1) : find_or_add_local(cur, var, 1);
            int c_start = add_const(m, jbo_val_i64(start_v));
            int c_end = add_const(m, jbo_val_i64(end_v));
            if (vi < 0 || c_start < 0 || c_end < 0) { snprintf(m->err, sizeof m->err, "bytecode overflow"); goto fail; }
            if (!emit(cur, VM_PUSH_CONST, c_start) ||
                !emit(cur, is_top ? VM_STORE_G : VM_STORE, vi)) {
                snprintf(m->err, sizeof m->err, "line %zu: bytecode overflow", line_no);
                goto fail;
            }
            size_t loop_pc = cur->ncode;
            if (!emit(cur, is_top ? VM_LOAD_G : VM_LOAD, vi) ||
                !emit(cur, VM_PUSH_CONST, c_end) ||
                !emit(cur, VM_LT, 0)) {
                snprintf(m->err, sizeof m->err, "line %zu: bytecode overflow", line_no);
                goto fail;
            }
            cf[ncf].kind = 2;
            cf[ncf].start_pc = loop_pc;
            cf[ncf].jz_pc = cur->ncode;
            cf[ncf].var_idx = vi;
            cf[ncf].is_top = is_top;
            ++ncf;
            if (!emit(cur, VM_JZ, 0)) { snprintf(m->err, sizeof m->err, "bytecode overflow"); goto fail; }
        } else if (!strcmp(line, "fanmo ro")) {
            if (!ncf || cf[ncf - 1].kind != 2) { snprintf(m->err, sizeof m->err, "unmatched fanmo ro"); goto fail; }
            --ncf;
            int vi = cf[ncf].var_idx;
            int is_top = cf[ncf].is_top;
            int c_one = add_const(m, jbo_val_i64(1));
            if (c_one < 0) { snprintf(m->err, sizeof m->err, "bytecode overflow"); goto fail; }
            if (!emit(cur, is_top ? VM_LOAD_G : VM_LOAD, vi) ||
                !emit(cur, VM_PUSH_CONST, c_one) ||
                !emit(cur, VM_ADD, 0) ||
                !emit(cur, is_top ? VM_STORE_G : VM_STORE, vi) ||
                !emit(cur, VM_JMP, (int32_t)cf[ncf].start_pc)) {
                snprintf(m->err, sizeof m->err, "line %zu: bytecode overflow", line_no);
                goto fail;
            }
            cur->insns[cf[ncf].jz_pc].a = (int32_t)cur->ncode;
        } else {
            const char *e = lower_stmt(m, cur, line, !in_fn);
            if (e) { snprintf(m->err, sizeof m->err, "line %zu: %s (in: %s)", line_no, e, line); goto fail; }
        }
        line = nl ? nl + 1 : NULL;
    }

    if (in_struct) { snprintf(m->err, sizeof m->err, "line %zu: missing fanmo stura", line_no); goto fail; }
    if (in_fn) { snprintf(m->err, sizeof m->err, "line %zu: missing fanmo fancu", line_no); goto fail; }
    if (!emit(&m->bfuncs[0], VM_RET, 0)) { snprintf(m->err, sizeof m->err, "bytecode overflow"); goto fail; }
    m->funcs = calloc(m->nfuncs, sizeof *m->funcs);
    if (!m->funcs) { snprintf(m->err, sizeof m->err, "out of memory"); goto fail; }
    for (size_t i = 0; i < m->nfuncs; ++i) {
        m->funcs[i].code = m->bfuncs[i].insns;
        m->funcs[i].ncode = m->bfuncs[i].ncode;
        m->funcs[i].nargs = m->bfuncs[i].nargs;
        m->funcs[i].nlocals = m->bfuncs[i].nlocals;
    }
    m->prog.funcs = m->funcs; m->prog.nfuncs = m->nfuncs;
    m->prog.consts = m->consts; m->prog.nconsts = m->nconsts;
    m->prog.libs = m->libs; m->prog.nlibs = m->nlibs;
    m->prog.binds = m->binds; m->prog.nbinds = m->nbinds;
    m->prog.structs = m->structs; m->prog.nstructs = m->nstructs;
    m->prog.nglobals = m->nglobals;
    m->prog.entry = 0;
    free(copy);
    *out_mod = m;
    return NULL;

fail:
    free(copy);
    const char *msg = m->err[0] ? m->err : "compile error";
    /* Keep error string static-safe by returning a copy or static buffer; here we use a static err */
    static char ret_err[256];
    snprintf(ret_err, sizeof ret_err, "%s", msg);
    jbo_vm_module_free(m);
    return ret_err;
}

const JboVmProgram *jbo_vm_module_program(const JboVmModule *mod) {
    return mod ? &mod->prog : NULL;
}

void jbo_vm_module_free(JboVmModule *mod) {
    if (!mod) return;
    for (size_t i = 0; i < mod->nfuncs; ++i) {
        free(mod->bfuncs[i].insns);
        free(mod->bfuncs[i].locals);
    }
    free(mod->bfuncs);
    free(mod->funcs);
    free(mod->consts);
    for (size_t i = 0; i < mod->nstrs; ++i) free(mod->strs[i]);
    free(mod->strs);
    free(mod->libs);
    free(mod->binds);
    free(mod->structs);
    free(mod->globals);
    free(mod->arrays);
    free(mod);
}
