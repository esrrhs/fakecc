#include "fakecc/debug.h"
#include "fakecc/common.h"
#include "fakecc/target.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DW_TAG_compile_unit       0x11
#define DW_TAG_base_type          0x24
#define DW_TAG_pointer_type       0x0f
#define DW_TAG_array_type         0x01
#define DW_TAG_subrange_type      0x21
#define DW_TAG_structure_type     0x13
#define DW_TAG_member             0x0d
#define DW_TAG_subprogram         0x2e
#define DW_TAG_formal_parameter   0x05
#define DW_TAG_variable           0x34
#define DW_TAG_call_site          0x48
/* DW_TAG_call_site_parameter is also 0x49 — same numeric value as
 * DW_AT_type; use the literal 0x49 in abbrevs for the tag. */

#define DW_CHILDREN_no            0x00
#define DW_CHILDREN_yes           0x01

#define DW_AT_location            0x02
#define DW_AT_name                0x03
#define DW_AT_byte_size           0x0b
#define DW_AT_stmt_list           0x10
#define DW_AT_low_pc              0x11
#define DW_AT_high_pc             0x12
#define DW_AT_language            0x13
#define DW_AT_comp_dir            0x1b
#define DW_AT_encoding            0x3e
#define DW_AT_frame_base          0x40
#define DW_AT_external            0x3f
#define DW_AT_prototyped          0x27
#define DW_AT_type                0x49
#define DW_AT_count               0x37
#define DW_AT_data_member_location 0x38
#define DW_AT_bit_size            0x0d
#define DW_AT_bit_offset          0x0c
#define DW_AT_call_value          0x7e
#define DW_AT_call_return_pc      0x7d
#define DW_AT_call_origin         0x7f

#define DW_FORM_addr              0x01
#define DW_FORM_data1             0x0b
#define DW_FORM_data2             0x05
#define DW_FORM_data4             0x06
#define DW_FORM_data8             0x07
#define DW_FORM_string            0x08
#define DW_FORM_strp              0x0e
#define DW_FORM_ref4              0x13
#define DW_FORM_sec_offset        0x17
#define DW_FORM_exprloc           0x18
#define DW_FORM_flag_present      0x19
#define DW_FORM_sdata             0x0d
#define DW_FORM_udata             0x0f

#define DW_ATE_boolean            0x02
#define DW_ATE_float              0x04
#define DW_ATE_signed             0x05
#define DW_ATE_signed_char        0x06
#define DW_ATE_unsigned           0x07
#define DW_ATE_unsigned_char      0x08

#define DW_OP_addr                0x03
#define DW_OP_deref               0x06
#define DW_OP_constu              0x10
#define DW_OP_consts              0x11
#define DW_OP_div                 0x1b
#define DW_OP_plus                0x22
#define DW_OP_minus               0x1c
#define DW_OP_neg                 0x29
#define DW_OP_lit0                0x30
#define DW_OP_reg0                0x50
#define DW_OP_breg0               0x70
#define DW_OP_fbreg               0x91
#define DW_OP_regx                0x90
#define DW_OP_bregx               0x92
#define DW_OP_implicit_value      0x9e
#define DW_OP_stack_value         0x9f
#define DW_OP_entry_value         0xa3

#define DW_LANG_C99               0x0c

#define DW_LNS_copy               1
#define DW_LNS_advance_pc         2
#define DW_LNS_advance_line       3
#define DW_LNS_set_file           4
#define DW_LNS_set_column         5
#define DW_LNS_set_prologue_end   10
#define DW_LNE_end_sequence       1
#define DW_LNE_set_address        2

#define DW_CFA_def_cfa            0x0c
#define DW_CFA_offset             0x80
#define DW_CFA_restore          0xc0
#define DW_CFA_advance_loc        0x40
#define DW_CFA_def_cfa_offset     0x0e
#define DW_CFA_def_cfa_register   0x0d
#define DW_CFA_nop                0x00
#define DW_CFA_advance_loc1       0x02
#define DW_CFA_advance_loc2       0x03
#define DW_CFA_advance_loc4       0x04

static void d_u8(Buffer *b, uint8_t v) { buffer_append(b, (const char *)&v, 1); }
static void d_u16(Buffer *b, uint16_t v) { buffer_append(b, (const char *)&v, 2); }
static void d_u32(Buffer *b, uint32_t v) { buffer_append(b, (const char *)&v, 4); }
static void d_u64(Buffer *b, uint64_t v) { buffer_append(b, (const char *)&v, 8); }
static void d_bytes(Buffer *b, const void *p, size_t n) {
    buffer_append(b, (const char *)p, n);
}
static void d_sleb(Buffer *b, int64_t v) {
    int more = 1;
    while (more) {
        uint8_t byte = (uint8_t)(v & 0x7f);
        v >>= 7;
        int sign = (byte & 0x40) != 0;
        if ((v == 0 && !sign) || (v == -1 && sign)) more = 0;
        else byte |= 0x80;
        d_u8(b, byte);
    }
}
static void d_uleb(Buffer *b, uint64_t v) {
    do {
        uint8_t byte = (uint8_t)(v & 0x7f);
        v >>= 7;
        if (v) byte |= 0x80;
        d_u8(b, byte);
    } while (v);
}

typedef struct { Buffer buf; } Strtab;
static void strtab_init(Strtab *s) { buffer_init(&s->buf); d_u8(&s->buf, 0); }
static void strtab_free(Strtab *s) { buffer_free(&s->buf); }
static uint32_t strtab_add(Strtab *s, const char *str) {
    if (!str) str = "";
    uint32_t off = (uint32_t)s->buf.len;
    d_bytes(&s->buf, str, strlen(str) + 1);
    return off;
}

void emit_module_add_dbg_line(EmitModule *m, const char *file, int line,
                              int col, size_t pc_off) {
    if (!file || line <= 0) return;
    if (m->num_dbg_lines > 0) {
        DebugLineEntry *last = &m->dbg_lines[m->num_dbg_lines - 1];
        if (last->pc_off == pc_off) {
            last->line = line;
            last->col = col;
            return;
        }
        if (last->line == line && last->col == col && last->file &&
            strcmp(last->file, file) == 0)
            return;
    }
    if (m->num_dbg_lines >= m->cap_dbg_lines) {
        size_t nc = m->cap_dbg_lines ? m->cap_dbg_lines * 2 : 16;
        m->dbg_lines = realloc(m->dbg_lines, nc * sizeof(DebugLineEntry));
        if (!m->dbg_lines) { fprintf(stderr, "fakecc: OOM\n"); exit(1); }
        m->cap_dbg_lines = nc;
    }
    DebugLineEntry *e = &m->dbg_lines[m->num_dbg_lines++];
    e->file = xstrdup(file);
    e->line = line;
    e->col = col;
    e->pc_off = pc_off;
}

int emit_module_add_dbg_func(EmitModule *m, const char *name,
                             const char *file, int line, size_t start_pc) {
    if (m->num_dbg_funcs >= m->cap_dbg_funcs) {
        size_t nc = m->cap_dbg_funcs ? m->cap_dbg_funcs * 2 : 4;
        m->dbg_funcs = realloc(m->dbg_funcs, nc * sizeof(DebugFunc));
        if (!m->dbg_funcs) { fprintf(stderr, "fakecc: OOM\n"); exit(1); }
        m->cap_dbg_funcs = nc;
    }
    DebugFunc *f = &m->dbg_funcs[m->num_dbg_funcs];
    memset(f, 0, sizeof(*f));
    f->name = xstrdup(name ? name : "");
    f->file = file ? xstrdup(file) : NULL;
    f->line = line;
    f->start_pc = start_pc;
    f->end_pc = start_pc;
    f->prologue_end_pc = start_pc;
    return (int)m->num_dbg_funcs++;
}

void emit_module_dbg_func_end(EmitModule *m, int func_idx, size_t end_pc,
                              size_t prologue_end_pc) {
    if (func_idx < 0 || (size_t)func_idx >= m->num_dbg_funcs) return;
    m->dbg_funcs[func_idx].end_pc = end_pc;
    m->dbg_funcs[func_idx].prologue_end_pc = prologue_end_pc;
}

void emit_module_dbg_func_frame(EmitModule *m, int func_idx,
                                size_t after_push_rbp_pc,
                                size_t after_mov_rbp_pc) {
    if (func_idx < 0 || (size_t)func_idx >= m->num_dbg_funcs) return;
    m->dbg_funcs[func_idx].after_push_rbp_pc = after_push_rbp_pc;
    m->dbg_funcs[func_idx].after_mov_rbp_pc = after_mov_rbp_pc;
    m->dbg_funcs[func_idx].frame_size = 0;
}

void emit_module_dbg_func_frame64(EmitModule *m, int func_idx,
                                  size_t after_stp_pc,
                                  size_t after_mov_fp_pc,
                                  size_t frame_size) {
    if (func_idx < 0 || (size_t)func_idx >= m->num_dbg_funcs) return;
    m->dbg_funcs[func_idx].after_push_rbp_pc = after_stp_pc;
    m->dbg_funcs[func_idx].after_mov_rbp_pc = after_mov_fp_pc;
    m->dbg_funcs[func_idx].frame_size = frame_size;
}

static void debug_members_copy(DebugMember **dst, size_t *ndst,
                               const DebugMember *src, size_t nsrc) {
    *dst = NULL;
    *ndst = 0;
    if (!src || nsrc == 0) return;
    *dst = xmalloc(nsrc * sizeof(DebugMember));
    *ndst = nsrc;
    for (size_t i = 0; i < nsrc; i++) {
        (*dst)[i] = src[i];
        (*dst)[i].name = src[i].name ? xstrdup(src[i].name) : NULL;
    }
}

static void debug_members_free(DebugMember *members, size_t n) {
    if (!members) return;
    for (size_t i = 0; i < n; i++) free(members[i].name);
    free(members);
}

static void debug_var_copy(DebugVar *dst, const DebugVar *src) {
    memset(dst, 0, sizeof(*dst));
    dst->name = src->name ? xstrdup(src->name) : NULL;
    dst->file = src->file ? xstrdup(src->file) : NULL;
    dst->line = src->line;
    dst->kind = src->kind;
    dst->type_tag = src->type_tag;
    dst->width = src->width;
    dst->is_unsigned = src->is_unsigned;
    dst->array_len = src->array_len;
    dst->type_name = src->type_name ? xstrdup(src->type_name) : NULL;
    dst->struct_size = src->struct_size;
    debug_members_copy(&dst->members, &dst->num_members,
                       src->members, src->num_members);
    dst->loc_kind = src->loc_kind;
    dst->rbp_offset = src->rbp_offset;
    dst->dwarf_reg = src->dwarf_reg;
    dst->const_imm = src->const_imm;
    dst->implicit_len = src->implicit_len;
    if (src->implicit && src->implicit_len > 0) {
        dst->implicit = xmalloc((size_t)src->implicit_len);
        memcpy(dst->implicit, src->implicit, (size_t)src->implicit_len);
    }
    dst->sym_name = src->sym_name ? xstrdup(src->sym_name) : NULL;
    dst->alloca_ssa = src->alloca_ssa;
    dst->param_idx = src->param_idx;
    dst->entry_dwarf_reg = src->entry_dwarf_reg;
    dst->addr_sect = src->addr_sect;
    dst->addr_off = src->addr_off;
    if (src->num_ranges > 0) {
        dst->ranges = xmalloc(src->num_ranges * sizeof(DebugLocRange));
        memcpy(dst->ranges, src->ranges,
               src->num_ranges * sizeof(DebugLocRange));
        dst->num_ranges = src->num_ranges;
        dst->cap_ranges = src->num_ranges;
    }
}

void debug_var_release(DebugVar *v) {
    free(v->name);
    free(v->file);
    free(v->sym_name);
    free(v->type_name);
    debug_members_free(v->members, v->num_members);
    free(v->implicit);
    free(v->ranges);
    v->name = NULL;
    v->file = NULL;
    v->sym_name = NULL;
    v->type_name = NULL;
    v->members = NULL;
    v->num_members = 0;
    v->implicit = NULL;
    v->implicit_len = 0;
    v->ranges = NULL;
    v->num_ranges = 0;
    v->cap_ranges = 0;
}

void debug_call_site_release(DebugCallSite *cs) {
    free(cs->callee_name);
    for (size_t i = 0; i < cs->num_params; i++)
        free(cs->params[i].value_expr);
    free(cs->params);
    cs->callee_name = NULL;
    cs->params = NULL;
    cs->num_params = 0;
}

void emit_module_add_dbg_var(EmitModule *m, int func_idx, const DebugVar *v) {
    if (func_idx < 0 || (size_t)func_idx >= m->num_dbg_funcs) return;
    DebugFunc *f = &m->dbg_funcs[func_idx];
    if (f->num_vars >= f->cap_vars) {
        size_t nc = f->cap_vars ? f->cap_vars * 2 : 4;
        f->vars = realloc(f->vars, nc * sizeof(DebugVar));
        if (!f->vars) { fprintf(stderr, "fakecc: OOM\n"); exit(1); }
        f->cap_vars = nc;
    }
    debug_var_copy(&f->vars[f->num_vars++], v);
}

static void debug_call_site_copy(DebugCallSite *dst, const DebugCallSite *src) {
    memset(dst, 0, sizeof(*dst));
    dst->call_pc = src->call_pc;
    dst->return_pc = src->return_pc;
    dst->callee_name = src->callee_name ? xstrdup(src->callee_name) : NULL;
    if (src->num_params > 0) {
        dst->params = xmalloc(src->num_params * sizeof(DebugCallSiteParam));
        dst->num_params = src->num_params;
        for (size_t i = 0; i < src->num_params; i++) {
            dst->params[i].dwarf_reg = src->params[i].dwarf_reg;
            dst->params[i].value_expr_len = src->params[i].value_expr_len;
            if (src->params[i].value_expr_len > 0) {
                dst->params[i].value_expr =
                    xmalloc(src->params[i].value_expr_len);
                memcpy(dst->params[i].value_expr, src->params[i].value_expr,
                       src->params[i].value_expr_len);
            } else {
                dst->params[i].value_expr = NULL;
            }
        }
    }
}

void emit_module_dbg_func_add_cfa(EmitModule *m, int func_idx,
                                  size_t pc, uint32_t cfa_off) {
    if (func_idx < 0 || (size_t)func_idx >= m->num_dbg_funcs) return;
    DebugFunc *f = &m->dbg_funcs[func_idx];
    if (f->num_cfa_events > 0 && f->cfa_events[f->num_cfa_events - 1].pc == pc) {
        f->cfa_events[f->num_cfa_events - 1].cfa_off = cfa_off;
        return;
    }
    if (f->num_cfa_events >= f->cap_cfa_events) {
        f->cap_cfa_events = f->cap_cfa_events ? f->cap_cfa_events * 2 : 8;
        f->cfa_events = xrealloc(f->cfa_events,
                                 f->cap_cfa_events * sizeof(*f->cfa_events));
    }
    f->cfa_events[f->num_cfa_events].pc = pc;
    f->cfa_events[f->num_cfa_events].cfa_off = cfa_off;
    f->num_cfa_events++;
}

void emit_module_add_dbg_call_site(EmitModule *m, int func_idx,
                                   const DebugCallSite *cs) {
    if (func_idx < 0 || (size_t)func_idx >= m->num_dbg_funcs) return;
    DebugFunc *f = &m->dbg_funcs[func_idx];
    if (f->num_call_sites >= f->cap_call_sites) {
        size_t nc = f->cap_call_sites ? f->cap_call_sites * 2 : 4;
        f->call_sites = realloc(f->call_sites, nc * sizeof(DebugCallSite));
        if (!f->call_sites) { fprintf(stderr, "fakecc: OOM\n"); exit(1); }
        f->cap_call_sites = nc;
    }
    debug_call_site_copy(&f->call_sites[f->num_call_sites++], cs);
}

void emit_module_add_dbg_global(EmitModule *m, const DebugVar *v) {
    if (m->num_dbg_globals >= m->cap_dbg_globals) {
        size_t nc = m->cap_dbg_globals ? m->cap_dbg_globals * 2 : 4;
        m->dbg_globals = realloc(m->dbg_globals, nc * sizeof(DebugVar));
        if (!m->dbg_globals) { fprintf(stderr, "fakecc: OOM\n"); exit(1); }
        m->cap_dbg_globals = nc;
    }
    debug_var_copy(&m->dbg_globals[m->num_dbg_globals++], v);
}

static void ser_str(Buffer *b, const char *s) {
    if (!s) s = "";
    uint32_t n = (uint32_t)strlen(s);
    d_u32(b, n);
    d_bytes(b, s, n);
}

static int deser_str(const unsigned char **p, const unsigned char *end, char **out) {
    if (*p + 4 > end) return -1;
    uint32_t n = (uint32_t)((*p)[0] | ((*p)[1] << 8) | ((*p)[2] << 16) | ((*p)[3] << 24));
    *p += 4;
    if (*p + n > end) return -1;
    *out = malloc(n + 1);
    if (!*out) return -1;
    memcpy(*out, *p, n);
    (*out)[n] = '\0';
    *p += n;
    return 0;
}

static uint32_t rd32(const unsigned char **p) {
    uint32_t v = (uint32_t)(*p)[0] | ((uint32_t)(*p)[1] << 8) | ((uint32_t)(*p)[2] << 16) | ((uint32_t)(*p)[3] << 24);
    *p += 4;
    return v;
}
static uint64_t rd64(const unsigned char **p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= (uint64_t)(*p)[i] << (8 * i);
    *p += 8;
    return v;
}

static void ser_var(Buffer *b, const DebugVar *v) {
    ser_str(b, v->name);
    ser_str(b, v->file);
    d_u32(b, (uint32_t)v->line);
    d_u8(b, (uint8_t)v->kind);
    d_u8(b, (uint8_t)v->type_tag);
    d_u32(b, (uint32_t)v->width);
    d_u8(b, (uint8_t)v->is_unsigned);
    d_u32(b, (uint32_t)v->array_len);
    ser_str(b, v->type_name);
    d_u32(b, (uint32_t)v->struct_size);
    d_u32(b, (uint32_t)v->num_members);
    for (size_t i = 0; i < v->num_members; i++) {
        const DebugMember *m = &v->members[i];
        ser_str(b, m->name);
        d_u32(b, (uint32_t)m->offset);
        d_u32(b, (uint32_t)m->bit_width);
        d_u32(b, (uint32_t)m->bit_offset);
        d_u8(b, (uint8_t)m->type_tag);
        d_u32(b, (uint32_t)m->width);
        d_u8(b, (uint8_t)m->is_unsigned);
    }
    d_u8(b, (uint8_t)v->loc_kind);
    d_u32(b, (uint32_t)v->rbp_offset);
    d_u32(b, (uint32_t)v->dwarf_reg);
    ser_str(b, v->sym_name);
    d_u32(b, (uint32_t)v->alloca_ssa);
    d_u32(b, (uint32_t)v->param_idx);
    d_u32(b, (uint32_t)v->entry_dwarf_reg);
    d_u32(b, (uint32_t)v->addr_sect);
    d_u64(b, (uint64_t)v->addr_off);
    d_u64(b, (uint64_t)v->const_imm);
    d_u32(b, (uint32_t)(v->implicit_len > 0 ? v->implicit_len : 0));
    if (v->implicit && v->implicit_len > 0)
        d_bytes(b, v->implicit, (size_t)v->implicit_len);
    d_u32(b, (uint32_t)v->num_ranges);
    for (size_t i = 0; i < v->num_ranges; i++) {
        const DebugLocRange *r = &v->ranges[i];
        d_u64(b, (uint64_t)r->pc_start);
        d_u64(b, (uint64_t)r->pc_end);
        d_u8(b, (uint8_t)r->loc_kind);
        d_u32(b, (uint32_t)r->rbp_offset);
        d_u32(b, (uint32_t)r->dwarf_reg);
        d_u64(b, (uint64_t)r->const_imm);
    }
}

static int deser_var(const unsigned char **p, const unsigned char *end, DebugVar *v) {
    memset(v, 0, sizeof(*v));
    if (deser_str(p, end, &v->name) < 0) return -1;
    if (deser_str(p, end, &v->file) < 0) return -1;
    if (*p + 4 > end) return -1;
    v->line = (int)rd32(p);
    if (*p + 1 > end) return -1;
    v->kind = (DebugVarKind)**p; (*p)++;
    if (*p + 1 > end) return -1;
    v->type_tag = (DebugTypeTag)**p; (*p)++;
    if (*p + 4 > end) return -1;
    v->width = (int)rd32(p);
    if (*p + 1 > end) return -1;
    v->is_unsigned = **p; (*p)++;
    if (*p + 4 > end) return -1;
    v->array_len = (int)rd32(p);
    if (deser_str(p, end, &v->type_name) < 0) return -1;
    if (v->type_name && v->type_name[0] == '\0') { free(v->type_name); v->type_name = NULL; }
    if (*p + 4 > end) return -1;
    v->struct_size = (int)rd32(p);
    if (*p + 4 > end) return -1;
    uint32_t nmembers = rd32(p);
    if (nmembers > 0) {
        v->members = xmalloc(nmembers * sizeof(DebugMember));
        v->num_members = nmembers;
        for (uint32_t i = 0; i < nmembers; i++) {
            DebugMember *m = &v->members[i];
            memset(m, 0, sizeof(*m));
            if (deser_str(p, end, &m->name) < 0) return -1;
            if (*p + 4 + 4 + 4 + 1 + 4 + 1 > end) return -1;
            m->offset = (int)rd32(p);
            m->bit_width = (int)rd32(p);
            m->bit_offset = (int)rd32(p);
            m->type_tag = (DebugTypeTag)**p; (*p)++;
            m->width = (int)rd32(p);
            m->is_unsigned = **p; (*p)++;
        }
    }
    if (*p + 1 > end) return -1;
    v->loc_kind = (DebugLocKind)**p; (*p)++;
    if (*p + 4 > end) return -1;
    v->rbp_offset = (int)rd32(p);
    if (*p + 4 > end) return -1;
    v->dwarf_reg = (int)rd32(p);
    if (deser_str(p, end, &v->sym_name) < 0) return -1;
    if (*p + 4 > end) return -1;
    v->alloca_ssa = (int)rd32(p);
    if (*p + 4 > end) return -1;
    v->param_idx = (int)rd32(p);
    if (*p + 4 > end) return -1;
    v->entry_dwarf_reg = (int)rd32(p);
    if (*p + 4 > end) return -1;
    v->addr_sect = (int)rd32(p);
    if (*p + 8 > end) return -1;
    v->addr_off = (size_t)rd64(p);
    if (*p + 8 > end) return -1;
    v->const_imm = (int64_t)rd64(p);
    if (*p + 4 > end) return -1;
    {
        uint32_t ilen = rd32(p);
        v->implicit_len = (int)ilen;
        if (ilen > 0) {
            if (*p + ilen > end) return -1;
            v->implicit = xmalloc(ilen);
            memcpy(v->implicit, *p, ilen);
            *p += ilen;
        }
    }
    if (*p + 4 > end) return -1;
    uint32_t nranges = rd32(p);
    if (nranges > 0) {
        v->ranges = xmalloc(nranges * sizeof(DebugLocRange));
        v->cap_ranges = nranges;
        for (uint32_t i = 0; i < nranges; i++) {
            if (*p + 33 > end) return -1;
            DebugLocRange *r = &v->ranges[i];
            memset(r, 0, sizeof(*r));
            r->pc_start = (size_t)rd64(p);
            r->pc_end = (size_t)rd64(p);
            r->loc_kind = (DebugLocKind)**p; (*p)++;
            r->rbp_offset = (int)rd32(p);
            r->dwarf_reg = (int)rd32(p);
            r->const_imm = (int64_t)rd64(p);
        }
        v->num_ranges = nranges;
    }
    return 0;
}

void debug_serialize(const EmitModule *m, Buffer *out) {
    d_bytes(out, "FDBG", 4);
    d_u32(out, 6);   /* v5: constant and implicit-value locations */
    ser_str(out, m->dbg_tu_name);
    d_u32(out, (uint32_t)m->num_dbg_lines);
    for (size_t i = 0; i < m->num_dbg_lines; i++) {
        const DebugLineEntry *e = &m->dbg_lines[i];
        ser_str(out, e->file);
        d_u32(out, (uint32_t)e->line);
        d_u32(out, (uint32_t)e->col);
        d_u64(out, (uint64_t)e->pc_off);
    }
    d_u32(out, (uint32_t)m->num_dbg_funcs);
    for (size_t i = 0; i < m->num_dbg_funcs; i++) {
        const DebugFunc *f = &m->dbg_funcs[i];
        ser_str(out, f->name);
        ser_str(out, f->file);
        d_u32(out, (uint32_t)f->line);
        d_u64(out, (uint64_t)f->start_pc);
        d_u64(out, (uint64_t)f->end_pc);
        d_u64(out, (uint64_t)f->prologue_end_pc);
        d_u64(out, (uint64_t)f->frame_size);
        d_u64(out, (uint64_t)f->after_push_rbp_pc);
        d_u64(out, (uint64_t)f->after_mov_rbp_pc);
        d_u32(out, (uint32_t)f->num_vars);
        for (size_t j = 0; j < f->num_vars; j++) ser_var(out, &f->vars[j]);
        d_u32(out, (uint32_t)f->num_call_sites);
        for (size_t j = 0; j < f->num_call_sites; j++) {
            const DebugCallSite *cs = &f->call_sites[j];
            d_u64(out, (uint64_t)cs->call_pc);
            d_u64(out, (uint64_t)cs->return_pc);
            ser_str(out, cs->callee_name);
            d_u32(out, (uint32_t)cs->num_params);
            for (size_t k = 0; k < cs->num_params; k++) {
                d_u32(out, (uint32_t)cs->params[k].dwarf_reg);
                d_u32(out, (uint32_t)cs->params[k].value_expr_len);
                if (cs->params[k].value_expr_len)
                    d_bytes(out, cs->params[k].value_expr,
                            cs->params[k].value_expr_len);
            }
        }
        d_u32(out, (uint32_t)f->num_cfa_events);
        for (size_t j = 0; j < f->num_cfa_events; j++) {
            d_u64(out, (uint64_t)f->cfa_events[j].pc);
            d_u32(out, f->cfa_events[j].cfa_off);
        }
    }
    d_u32(out, (uint32_t)m->num_dbg_globals);
    for (size_t i = 0; i < m->num_dbg_globals; i++)
        ser_var(out, &m->dbg_globals[i]);
}

int debug_deserialize(EmitModule *m, const unsigned char *data, size_t len) {
    const unsigned char *p = data, *end = data + len;
    if (len < 8 || memcmp(p, "FDBG", 4) != 0) return -1;
    p += 4;
    uint32_t fdbg_ver = rd32(&p);
    if (fdbg_ver != 5 && fdbg_ver != 6) return -1;
    if (deser_str(&p, end, &m->dbg_tu_name) < 0) return -1;
    if (p + 4 > end) return -1;
    uint32_t nlines = rd32(&p);
    for (uint32_t i = 0; i < nlines; i++) {
        char *file = NULL;
        if (deser_str(&p, end, &file) < 0) return -1;
        if (p + 16 > end) { free(file); return -1; }
        int line = (int)rd32(&p), col = (int)rd32(&p);
        uint64_t pc = rd64(&p);
        emit_module_add_dbg_line(m, file, line, col, (size_t)pc);
        free(file);
    }
    if (p + 4 > end) return -1;
    uint32_t nfuncs = rd32(&p);
    for (uint32_t i = 0; i < nfuncs; i++) {
        char *name = NULL, *file = NULL;
        if (deser_str(&p, end, &name) < 0) return -1;
        if (deser_str(&p, end, &file) < 0) { free(name); return -1; }
        if (p + 4 + 24 + 24 + 4 > end) { free(name); free(file); return -1; }
        int line = (int)rd32(&p);
        uint64_t start = rd64(&p), endpc = rd64(&p), prol = rd64(&p);
        uint64_t fsize = rd64(&p), apush = rd64(&p), amov = rd64(&p);
        uint32_t nvars = rd32(&p);
        int fi = emit_module_add_dbg_func(m, name, file, line, (size_t)start);
        emit_module_dbg_func_end(m, fi, (size_t)endpc, (size_t)prol);
        emit_module_dbg_func_frame64(m, fi, (size_t)apush, (size_t)amov,
                                     (size_t)fsize);
        free(name); free(file);
        for (uint32_t j = 0; j < nvars; j++) {
            DebugVar v;
            if (deser_var(&p, end, &v) < 0) return -1;
            emit_module_add_dbg_var(m, fi, &v);
            debug_var_release(&v);
        }
        if (p + 4 > end) return -1;
        uint32_t ncs = rd32(&p);
        for (uint32_t j = 0; j < ncs; j++) {
            DebugCallSite cs;
            memset(&cs, 0, sizeof(cs));
            if (p + 16 > end) return -1;
            cs.call_pc = (size_t)rd64(&p);
            cs.return_pc = (size_t)rd64(&p);
            if (deser_str(&p, end, &cs.callee_name) < 0) return -1;
            if (cs.callee_name && cs.callee_name[0] == '\0') {
                free(cs.callee_name); cs.callee_name = NULL;
            }
            if (p + 4 > end) { debug_call_site_release(&cs); return -1; }
            uint32_t np = rd32(&p);
            if (np > 0) {
                cs.params = xmalloc(np * sizeof(DebugCallSiteParam));
                cs.num_params = np;
                for (uint32_t k = 0; k < np; k++) {
                    if (p + 8 > end) { debug_call_site_release(&cs); return -1; }
                    cs.params[k].dwarf_reg = (int)rd32(&p);
                    uint32_t elen = rd32(&p);
                    cs.params[k].value_expr_len = elen;
                    if (elen > 0) {
                        if (p + elen > end) { debug_call_site_release(&cs); return -1; }
                        cs.params[k].value_expr = xmalloc(elen);
                        memcpy(cs.params[k].value_expr, p, elen);
                        p += elen;
                    } else {
                        cs.params[k].value_expr = NULL;
                    }
                }
            }
            emit_module_add_dbg_call_site(m, fi, &cs);
            debug_call_site_release(&cs);
        }
        if (fdbg_ver >= 6) {
            if (p + 4 > end) return -1;
            uint32_t ncfa = rd32(&p);
            for (uint32_t j = 0; j < ncfa; j++) {
                if (p + 12 > end) return -1;
                uint64_t cpc = rd64(&p);
                uint32_t coff = rd32(&p);
                emit_module_dbg_func_add_cfa(m, fi, (size_t)cpc, coff);
            }
        }
    }
    if (p + 4 > end) return -1;
    uint32_t nglobs = rd32(&p);
    for (uint32_t i = 0; i < nglobs; i++) {
        DebugVar v;
        if (deser_var(&p, end, &v) < 0) return -1;
        emit_module_add_dbg_global(m, &v);
        debug_var_release(&v);
    }
    return 0;
}

static uint64_t resolve_sym_addr(const EmitModule *m, const char *name,
                                 uint64_t text_base,
                                 const uint64_t *sec_vaddr) {
    (void)text_base;
    if (!name) return 0;
    for (size_t i = 0; i < m->num_syms; i++) {
        if (!m->syms[i].name || strcmp(m->syms[i].name, name) != 0) continue;
        unsigned sh = m->syms[i].shndx;
        if (sh == SECT_UNDEF) continue;
        /* SHN_COMMON (0xfff2) and friends are not section indices at all, so
         * they must not reach sec_vaddr[]. */
        if (sec_vaddr && sh < 16) return sec_vaddr[sh] + m->syms[i].value;
        return m->syms[i].value;
    }
    return 0;
}

typedef struct {
    DebugTypeTag tag;
    int width, is_unsigned, array_len;
    char *type_name;   /* struct tag for named structs / ptr-to-struct; may be NULL */
    uint32_t offset;
} TypeDie;
typedef struct { TypeDie *data; size_t len, cap; } TypeDieCache;

static uint32_t type_die_get(TypeDieCache *c, Buffer *info, DebugTypeTag tag,
                             int width, int is_unsigned, int array_len);
static uint32_t type_die_struct(TypeDieCache *c, Buffer *info,
                                const char *tag_name, int width,
                                const DebugMember *members, size_t nmembers);
static uint32_t type_die_ptr(TypeDieCache *c, Buffer *info,
                             uint32_t pointee_off);

static int type_die_match(const TypeDie *td, DebugTypeTag tag, int width,
                          int is_unsigned, int array_len, const char *type_name) {
    if (td->tag != tag || td->width != width || td->is_unsigned != is_unsigned
        || td->array_len != array_len)
        return 0;
    if (!td->type_name && !type_name) return 1;
    if (!td->type_name || !type_name) return 0;
    return strcmp(td->type_name, type_name) == 0;
}

static TypeDie *type_die_push(TypeDieCache *c, DebugTypeTag tag, int width,
                              int is_unsigned, int array_len,
                              const char *type_name, uint32_t off) {
    if (c->len >= c->cap) {
        size_t nc = c->cap ? c->cap * 2 : 8;
        c->data = realloc(c->data, nc * sizeof(TypeDie));
        if (!c->data) { fprintf(stderr, "fakecc: OOM\n"); exit(1); }
        c->cap = nc;
    }
    TypeDie *td = &c->data[c->len++];
    td->tag = tag;
    td->width = width;
    td->is_unsigned = is_unsigned;
    td->array_len = array_len;
    td->type_name = type_name ? xstrdup(type_name) : NULL;
    td->offset = off;
    return td;
}

static uint32_t type_die_get(TypeDieCache *c, Buffer *info, DebugTypeTag tag,
                             int width, int is_unsigned, int array_len) {
    for (size_t i = 0; i < c->len; i++) {
        if (type_die_match(&c->data[i], tag, width, is_unsigned, array_len, NULL))
            return c->data[i].offset;
    }
    /* Create referenced types first so their DIEs are not nested inside ours. */
    uint32_t pointee_off = 0, elem_off = 0;
    if (tag == DBG_TY_PTR)
        pointee_off = type_die_get(c, info, DBG_TY_INT, 4, 0, 0);
    else if (tag == DBG_TY_ARRAY) {
        int elem_w = array_len > 0 ? width / array_len : width;
        if (elem_w <= 0) elem_w = 4;
        elem_off = type_die_get(c, info, DBG_TY_INT, elem_w, is_unsigned, 0);
    }

    uint32_t off = (uint32_t)info->len;
    if (tag == DBG_TY_PTR) {
        d_uleb(info, 3);
        d_u32(info, pointee_off);
    } else if (tag == DBG_TY_ARRAY) {
        d_uleb(info, 4);
        d_u32(info, elem_off);
        d_uleb(info, 5);
        d_u32(info, (uint32_t)(array_len > 0 ? array_len : 1));
        d_u8(info, 0);
    } else if (tag == DBG_TY_STRUCT) {
        /* Anonymous / size-only struct (no members available). */
        d_uleb(info, 6);
        d_u8(info, 0);   /* empty name */
        d_u32(info, (uint32_t)(width > 0 ? width : 1));
        d_u8(info, 0);   /* no children */
    } else {
        d_uleb(info, 2);
        const char *nm = "int";
        uint8_t enc = DW_ATE_signed;
        if (tag == DBG_TY_BOOL) { nm = "_Bool"; enc = DW_ATE_boolean; width = 1; }
        else if (tag == DBG_TY_FLOAT) {
            if (width == 4) { nm = "float"; enc = DW_ATE_float; }
            else if (width == 16) { nm = "long double"; enc = DW_ATE_float; }
            else { nm = "double"; enc = DW_ATE_float; width = 8; }
        } else if (tag == DBG_TY_VOID) { nm = "void"; enc = DW_ATE_signed; width = 1; }
        else if (width == 1) {
            nm = is_unsigned ? "unsigned char" : "signed char";
            enc = is_unsigned ? DW_ATE_unsigned_char : DW_ATE_signed_char;
        } else if (width == 2) {
            nm = is_unsigned ? "unsigned short" : "short";
            enc = is_unsigned ? DW_ATE_unsigned : DW_ATE_signed;
        } else if (width == 8) {
            nm = is_unsigned ? "unsigned long" : "long";
            enc = is_unsigned ? DW_ATE_unsigned : DW_ATE_signed;
        } else {
            nm = is_unsigned ? "unsigned int" : "int";
            enc = is_unsigned ? DW_ATE_unsigned : DW_ATE_signed;
            width = 4;
        }
        d_bytes(info, nm, strlen(nm) + 1);
        d_u8(info, enc);
        d_u8(info, (uint8_t)width);
    }
    type_die_push(c, tag, width, is_unsigned, array_len, NULL, off);
    return off;
}

static uint32_t type_die_ptr(TypeDieCache *c, Buffer *info, uint32_t pointee_off) {
    /* Pointer DIEs are not cached by pointee (rare enough); always emit. */
    uint32_t off = (uint32_t)info->len;
    d_uleb(info, 3);
    d_u32(info, pointee_off);
    return off;
}

static uint32_t type_die_struct(TypeDieCache *c, Buffer *info,
                                const char *tag_name, int width,
                                const DebugMember *members, size_t nmembers) {
    if (tag_name) {
        for (size_t i = 0; i < c->len; i++) {
            if (type_die_match(&c->data[i], DBG_TY_STRUCT, width, 0, 0, tag_name))
                return c->data[i].offset;
        }
    }
    /* Emit member types first so their DIEs are siblings, not nested. */
    uint32_t *mem_ty = NULL;
    if (nmembers > 0) {
        mem_ty = xmalloc(nmembers * sizeof(uint32_t));
        for (size_t i = 0; i < nmembers; i++) {
            const DebugMember *m = &members[i];
            mem_ty[i] = type_die_get(c, info, m->type_tag, m->width,
                                     m->is_unsigned, 0);
        }
    }
    uint32_t off = (uint32_t)info->len;
    d_uleb(info, 6);  /* structure_type with children */
    if (tag_name) d_bytes(info, tag_name, strlen(tag_name) + 1);
    else d_u8(info, 0);
    d_u32(info, (uint32_t)(width > 0 ? width : 1));
    for (size_t i = 0; i < nmembers; i++) {
        const DebugMember *m = &members[i];
        if (m->bit_width > 0) {
            d_uleb(info, 14);  /* member with bitfield attrs */
            if (m->name) d_bytes(info, m->name, strlen(m->name) + 1);
            else d_u8(info, 0);
            d_u32(info, mem_ty[i]);
            d_u32(info, (uint32_t)m->offset);
            d_u8(info, (uint8_t)m->bit_width);
            d_u8(info, (uint8_t)m->bit_offset);
        } else {
            d_uleb(info, 13);  /* ordinary member */
            if (m->name) d_bytes(info, m->name, strlen(m->name) + 1);
            else d_u8(info, 0);
            d_u32(info, mem_ty[i]);
            d_u32(info, (uint32_t)m->offset);
        }
    }
    d_u8(info, 0);  /* end of children */
    free(mem_ty);
    type_die_push(c, DBG_TY_STRUCT, width, 0, 0, tag_name, off);
    return off;
}

static uint32_t type_for_var(TypeDieCache *c, Buffer *info, const DebugVar *v) {
    if (v->type_tag == DBG_TY_STRUCT && (v->type_name || v->num_members > 0)) {
        int sz = v->struct_size > 0 ? v->struct_size : v->width;
        return type_die_struct(c, info, v->type_name, sz,
                               v->members, v->num_members);
    }
    if (v->type_tag == DBG_TY_PTR && v->type_name && v->num_members > 0) {
        /* Pointer to a named struct: emit the struct DIE, then a pointer DIE
         * that references it (so `print q->x` works). */
        int sz = v->struct_size > 0 ? v->struct_size : 1;
        uint32_t st = type_die_struct(c, info, v->type_name, sz,
                                      v->members, v->num_members);
        for (size_t i = 0; i < c->len; i++) {
            if (type_die_match(&c->data[i], DBG_TY_PTR, 8, 0, 0, v->type_name))
                return c->data[i].offset;
        }
        uint32_t off = type_die_ptr(c, info, st);
        type_die_push(c, DBG_TY_PTR, 8, 0, 0, v->type_name, off);
        return off;
    }
    return type_die_get(c, info, v->type_tag, v->width, v->is_unsigned, v->array_len);
}

/* Write one DWARF location expression for a register/stack/entry-value home. */
static void emit_loc_bytes(Buffer *expr, DebugLocKind kind, int rbp_offset,
                           int dwarf_reg, int64_t const_imm,
                           const unsigned char *implicit, int implicit_len,
                           DebugTypeTag type_tag, int width) {
    if (kind == DBG_LOC_FBREG) {
        d_u8(expr, DW_OP_fbreg); d_sleb(expr, rbp_offset);
    } else if (kind == DBG_LOC_REG) {
        if (dwarf_reg >= 0 && dwarf_reg <= 31)
            d_u8(expr, (uint8_t)(DW_OP_reg0 + dwarf_reg));
        else { d_u8(expr, DW_OP_regx); d_uleb(expr, (uint64_t)dwarf_reg); }
    } else if (kind == DBG_LOC_FBREG_VALUE) {
        d_u8(expr, DW_OP_fbreg); d_sleb(expr, rbp_offset);
        d_u8(expr, DW_OP_stack_value);
    } else if (kind == DBG_LOC_CONST) {
        if (type_tag == DBG_TY_FLOAT && (width == 4 || width == 8)) {
            size_t flen = (size_t)width;
            unsigned char fbytes[8];
            uint64_t bits = (uint64_t)const_imm;
            for (size_t bi = 0; bi < flen; bi++)
                fbytes[bi] = (unsigned char)(bits >> (8 * bi));
            d_u8(expr, DW_OP_implicit_value);
            d_uleb(expr, flen);
            d_bytes(expr, fbytes, flen);
        } else {
            /* The bits are the variable's value.  consts covers both a negative
             * signed immediate and an unsigned value that still fits in int64
             * (4000000000).  The DIE's type tells the debugger how to print it. */
            if (const_imm < 0) {
                d_u8(expr, DW_OP_consts);
                d_sleb(expr, const_imm);
            } else {
                d_u8(expr, DW_OP_constu);
                d_uleb(expr, (uint64_t)const_imm);
            }
            d_u8(expr, DW_OP_stack_value);
        }
    } else if (kind == DBG_LOC_REG_DIV && const_imm > 1) {
        if (dwarf_reg >= 0 && dwarf_reg <= 31) {
            d_u8(expr, (uint8_t)(DW_OP_breg0 + dwarf_reg));
            d_sleb(expr, 0);
        } else {
            d_u8(expr, DW_OP_bregx);
            d_uleb(expr, (uint64_t)dwarf_reg);
            d_sleb(expr, 0);
        }
        d_u8(expr, DW_OP_consts);
        d_sleb(expr, const_imm);
        d_u8(expr, DW_OP_div);
        d_u8(expr, DW_OP_stack_value);
    } else if (kind == DBG_LOC_FBREG_DIV && const_imm > 1) {
        d_u8(expr, DW_OP_fbreg);
        d_sleb(expr, rbp_offset);
        d_u8(expr, DW_OP_deref);
        d_u8(expr, DW_OP_consts);
        d_sleb(expr, const_imm);
        d_u8(expr, DW_OP_div);
        d_u8(expr, DW_OP_stack_value);
    } else if (kind == DBG_LOC_IMPLICIT && implicit && implicit_len > 0) {
        d_u8(expr, DW_OP_implicit_value);
        d_uleb(expr, (uint64_t)implicit_len);
        d_bytes(expr, implicit, (size_t)implicit_len);
    } else if (kind == DBG_LOC_ENTRY_VALUE) {
        /* DW_OP_entry_value <len> DW_OP_regN ; DW_OP_stack_value */
        Buffer inner; buffer_init(&inner);
        if (dwarf_reg >= 0 && dwarf_reg <= 31)
            d_u8(&inner, (uint8_t)(DW_OP_reg0 + dwarf_reg));
        else { d_u8(&inner, DW_OP_regx); d_uleb(&inner, (uint64_t)dwarf_reg); }
        d_u8(expr, DW_OP_entry_value);
        d_uleb(expr, inner.len);
        d_bytes(expr, inner.data, inner.len);
        buffer_free(&inner);
        d_u8(expr, DW_OP_stack_value);
    }
}

static void emit_location_expr(Buffer *b, const DebugVar *v,
                               const EmitModule *m, uint64_t text_base,
                               const uint64_t *sec_vaddr) {
    Buffer expr; buffer_init(&expr);
    if (v->loc_kind == DBG_LOC_ADDR) {
        uint64_t addr;
        if (sec_vaddr && v->addr_sect > 0)
            addr = sec_vaddr[v->addr_sect] + (uint64_t)v->addr_off;
        else
            addr = resolve_sym_addr(m, v->sym_name ? v->sym_name : v->name,
                                    text_base, sec_vaddr);
        d_u8(&expr, DW_OP_addr); d_u64(&expr, addr);
    } else {
        emit_loc_bytes(&expr, v->loc_kind, v->rbp_offset, v->dwarf_reg,
                       v->const_imm, v->implicit, v->implicit_len, v->type_tag, v->width);
    }
    d_uleb(b, expr.len);
    d_bytes(b, expr.data, expr.len);
    buffer_free(&expr);
}

/* Append a variable's location list to .debug_loc and return its offset.
 * Entries are relative to a base address selection entry holding the start
 * of .text, so the ranges are just module-relative code offsets. */
static uint32_t emit_loclist(Buffer *loc, const DebugVar *v,
                             uint64_t text_base) {
    uint32_t off = (uint32_t)loc->len;
    d_u64(loc, 0xffffffffffffffffULL);
    d_u64(loc, text_base);
    for (size_t i = 0; i < v->num_ranges; i++) {
        const DebugLocRange *r = &v->ranges[i];
        Buffer expr; buffer_init(&expr);
        emit_loc_bytes(&expr, r->loc_kind, r->rbp_offset, r->dwarf_reg,
                       r->const_imm, NULL, 0, v->type_tag, v->width);
        d_u64(loc, (uint64_t)r->pc_start);
        d_u64(loc, (uint64_t)r->pc_end);
        d_u16(loc, (uint16_t)expr.len);
        d_bytes(loc, expr.data, expr.len);
        buffer_free(&expr);
    }
    d_u64(loc, 0);
    d_u64(loc, 0);
    return off;
}

static void emit_abbrevs(Buffer *ab) {
    d_uleb(ab, 1); d_uleb(ab, DW_TAG_compile_unit); d_u8(ab, DW_CHILDREN_yes);
    d_uleb(ab, DW_AT_name); d_uleb(ab, DW_FORM_strp);
    d_uleb(ab, DW_AT_comp_dir); d_uleb(ab, DW_FORM_strp);
    d_uleb(ab, DW_AT_language); d_uleb(ab, DW_FORM_data1);
    d_uleb(ab, DW_AT_low_pc); d_uleb(ab, DW_FORM_addr);
    d_uleb(ab, DW_AT_high_pc); d_uleb(ab, DW_FORM_data8);
    d_uleb(ab, DW_AT_stmt_list); d_uleb(ab, DW_FORM_sec_offset);
    d_uleb(ab, 0); d_uleb(ab, 0);

    d_uleb(ab, 2); d_uleb(ab, DW_TAG_base_type); d_u8(ab, DW_CHILDREN_no);
    d_uleb(ab, DW_AT_name); d_uleb(ab, DW_FORM_string);
    d_uleb(ab, DW_AT_encoding); d_uleb(ab, DW_FORM_data1);
    d_uleb(ab, DW_AT_byte_size); d_uleb(ab, DW_FORM_data1);
    d_uleb(ab, 0); d_uleb(ab, 0);

    d_uleb(ab, 3); d_uleb(ab, DW_TAG_pointer_type); d_u8(ab, DW_CHILDREN_no);
    d_uleb(ab, DW_AT_type); d_uleb(ab, DW_FORM_ref4);
    d_uleb(ab, 0); d_uleb(ab, 0);

    d_uleb(ab, 4); d_uleb(ab, DW_TAG_array_type); d_u8(ab, DW_CHILDREN_yes);
    d_uleb(ab, DW_AT_type); d_uleb(ab, DW_FORM_ref4);
    d_uleb(ab, 0); d_uleb(ab, 0);

    d_uleb(ab, 5); d_uleb(ab, DW_TAG_subrange_type); d_u8(ab, DW_CHILDREN_no);
    d_uleb(ab, DW_AT_count); d_uleb(ab, DW_FORM_data4);
    d_uleb(ab, 0); d_uleb(ab, 0);

    d_uleb(ab, 6); d_uleb(ab, DW_TAG_structure_type); d_u8(ab, DW_CHILDREN_yes);
    d_uleb(ab, DW_AT_name); d_uleb(ab, DW_FORM_string);
    d_uleb(ab, DW_AT_byte_size); d_uleb(ab, DW_FORM_data4);
    d_uleb(ab, 0); d_uleb(ab, 0);

    d_uleb(ab, 7); d_uleb(ab, DW_TAG_subprogram); d_u8(ab, DW_CHILDREN_yes);
    d_uleb(ab, DW_AT_name); d_uleb(ab, DW_FORM_strp);
    d_uleb(ab, DW_AT_low_pc); d_uleb(ab, DW_FORM_addr);
    d_uleb(ab, DW_AT_high_pc); d_uleb(ab, DW_FORM_data8);
    d_uleb(ab, DW_AT_frame_base); d_uleb(ab, DW_FORM_exprloc);
    d_uleb(ab, DW_AT_external); d_uleb(ab, DW_FORM_flag_present);
    d_uleb(ab, DW_AT_prototyped); d_uleb(ab, DW_FORM_flag_present);
    d_uleb(ab, 0); d_uleb(ab, 0);

    d_uleb(ab, 8); d_uleb(ab, DW_TAG_formal_parameter); d_u8(ab, DW_CHILDREN_no);
    d_uleb(ab, DW_AT_name); d_uleb(ab, DW_FORM_strp);
    d_uleb(ab, DW_AT_type); d_uleb(ab, DW_FORM_ref4);
    d_uleb(ab, DW_AT_location); d_uleb(ab, DW_FORM_exprloc);
    d_uleb(ab, 0); d_uleb(ab, 0);

    d_uleb(ab, 9); d_uleb(ab, DW_TAG_variable); d_u8(ab, DW_CHILDREN_no);
    d_uleb(ab, DW_AT_name); d_uleb(ab, DW_FORM_strp);
    d_uleb(ab, DW_AT_type); d_uleb(ab, DW_FORM_ref4);
    d_uleb(ab, DW_AT_location); d_uleb(ab, DW_FORM_exprloc);
    d_uleb(ab, 0); d_uleb(ab, 0);

    d_uleb(ab, 10); d_uleb(ab, DW_TAG_variable); d_u8(ab, DW_CHILDREN_no);
    d_uleb(ab, DW_AT_name); d_uleb(ab, DW_FORM_strp);
    d_uleb(ab, DW_AT_type); d_uleb(ab, DW_FORM_ref4);
    d_uleb(ab, DW_AT_location); d_uleb(ab, DW_FORM_exprloc);
    d_uleb(ab, DW_AT_external); d_uleb(ab, DW_FORM_flag_present);
    d_uleb(ab, 0); d_uleb(ab, 0);

    /* 11/12 mirror 8/9 for optimized variables whose home changes: the
     * location is a .debug_loc offset rather than a single expression. */
    d_uleb(ab, 11); d_uleb(ab, DW_TAG_formal_parameter); d_u8(ab, DW_CHILDREN_no);
    d_uleb(ab, DW_AT_name); d_uleb(ab, DW_FORM_strp);
    d_uleb(ab, DW_AT_type); d_uleb(ab, DW_FORM_ref4);
    d_uleb(ab, DW_AT_location); d_uleb(ab, DW_FORM_sec_offset);
    d_uleb(ab, 0); d_uleb(ab, 0);

    d_uleb(ab, 12); d_uleb(ab, DW_TAG_variable); d_u8(ab, DW_CHILDREN_no);
    d_uleb(ab, DW_AT_name); d_uleb(ab, DW_FORM_strp);
    d_uleb(ab, DW_AT_type); d_uleb(ab, DW_FORM_ref4);
    d_uleb(ab, DW_AT_location); d_uleb(ab, DW_FORM_sec_offset);
    d_uleb(ab, 0); d_uleb(ab, 0);

    d_uleb(ab, 13); d_uleb(ab, DW_TAG_member); d_u8(ab, DW_CHILDREN_no);
    d_uleb(ab, DW_AT_name); d_uleb(ab, DW_FORM_string);
    d_uleb(ab, DW_AT_type); d_uleb(ab, DW_FORM_ref4);
    d_uleb(ab, DW_AT_data_member_location); d_uleb(ab, DW_FORM_data4);
    d_uleb(ab, 0); d_uleb(ab, 0);

    d_uleb(ab, 14); d_uleb(ab, DW_TAG_member); d_u8(ab, DW_CHILDREN_no);
    d_uleb(ab, DW_AT_name); d_uleb(ab, DW_FORM_string);
    d_uleb(ab, DW_AT_type); d_uleb(ab, DW_FORM_ref4);
    d_uleb(ab, DW_AT_data_member_location); d_uleb(ab, DW_FORM_data4);
    d_uleb(ab, DW_AT_bit_size); d_uleb(ab, DW_FORM_data1);
    d_uleb(ab, DW_AT_bit_offset); d_uleb(ab, DW_FORM_data1);
    d_uleb(ab, 0); d_uleb(ab, 0);

    d_uleb(ab, 15); d_uleb(ab, DW_TAG_call_site); d_u8(ab, DW_CHILDREN_yes);
    d_uleb(ab, DW_AT_call_return_pc); d_uleb(ab, DW_FORM_addr);
    d_uleb(ab, DW_AT_call_origin); d_uleb(ab, DW_FORM_ref4);
    d_uleb(ab, 0); d_uleb(ab, 0);

    d_uleb(ab, 16); d_uleb(ab, 0x49); /* DW_TAG_call_site_parameter */
    d_u8(ab, DW_CHILDREN_no);
    d_uleb(ab, DW_AT_location); d_uleb(ab, DW_FORM_exprloc);
    d_uleb(ab, DW_AT_call_value); d_uleb(ab, DW_FORM_exprloc);
    d_uleb(ab, 0); d_uleb(ab, 0);

    d_uleb(ab, 0);
}

static void emit_debug_line(const EmitModule *m, uint64_t text_base, Buffer *line) {
    const char **files = NULL;
    size_t nfiles = 0, cfiles = 0;
    for (size_t i = 0; i < m->num_dbg_lines; i++) {
        const char *f = m->dbg_lines[i].file;
        if (!f) continue;
        int found = 0;
        for (size_t j = 0; j < nfiles; j++)
            if (strcmp(files[j], f) == 0) { found = 1; break; }
        if (!found) {
            if (nfiles >= cfiles) { cfiles = cfiles ? cfiles * 2 : 4; files = realloc(files, cfiles * sizeof(char *)); }
            files[nfiles++] = f;
        }
    }
    if (m->dbg_tu_name) {
        int found = 0;
        for (size_t j = 0; j < nfiles; j++)
            if (strcmp(files[j], m->dbg_tu_name) == 0) { found = 1; break; }
        if (!found) {
            if (nfiles >= cfiles) { cfiles = cfiles ? cfiles * 2 : 4; files = realloc(files, cfiles * sizeof(char *)); }
            files[nfiles++] = m->dbg_tu_name;
        }
    }
    if (nfiles == 0) {
        files = realloc(files, sizeof(char *));
        files[0] = m->dbg_tu_name ? m->dbg_tu_name : "unknown.c";
        nfiles = 1;
    }

    Buffer hdr; buffer_init(&hdr);
    d_u32(&hdr, 0);
    d_u16(&hdr, 4);
    d_u32(&hdr, 0);
    size_t header_length_off = hdr.len - 4;
    /* minimum_instruction_length, maximum_operations_per_instruction,
     * default_is_stmt, line_base, line_range, opcode_base. */
    d_u8(&hdr, 1); d_u8(&hdr, 1); d_u8(&hdr, 1); d_u8(&hdr, 1); d_u8(&hdr, 1);
    d_u8(&hdr, 13);
    /* standard_opcode_lengths for opcodes 1..12.  Going up to 12 is what makes
     * DW_LNS_set_prologue_end usable; a consumer rejects opcodes at or above
     * opcode_base as special opcodes instead.  We never emit special opcodes,
     * so raising the base costs nothing. */
    d_u8(&hdr, 0); d_u8(&hdr, 1); d_u8(&hdr, 1); d_u8(&hdr, 1);
    d_u8(&hdr, 1); d_u8(&hdr, 0); d_u8(&hdr, 0); d_u8(&hdr, 0);
    d_u8(&hdr, 1); d_u8(&hdr, 0); d_u8(&hdr, 0); d_u8(&hdr, 1);
    d_u8(&hdr, 0);   /* empty include_directories */
    for (size_t i = 0; i < nfiles; i++) {
        d_bytes(&hdr, files[i], strlen(files[i]) + 1);
        d_uleb(&hdr, 0); d_uleb(&hdr, 0); d_uleb(&hdr, 0);
    }
    d_u8(&hdr, 0);
    uint32_t header_length = (uint32_t)(hdr.len - (header_length_off + 4));
    memcpy(hdr.data + header_length_off, &header_length, 4);

    Buffer prog; buffer_init(&prog);
    int cur_file = 1, cur_line = 1, have_set_addr = 0;
    uint64_t cur_addr = text_base;
    for (size_t i = 0; i < m->num_dbg_lines; i++) {
        const DebugLineEntry *e = &m->dbg_lines[i];
        uint64_t addr = text_base + e->pc_off;
        int file_idx = 1;
        for (size_t j = 0; j < nfiles; j++)
            if (e->file && strcmp(files[j], e->file) == 0) { file_idx = (int)j + 1; break; }
        if (!have_set_addr || addr < cur_addr) {
            d_u8(&prog, 0); d_uleb(&prog, 9); d_u8(&prog, DW_LNE_set_address); d_u64(&prog, addr);
            cur_addr = addr; have_set_addr = 1;
        } else if (addr > cur_addr) {
            d_u8(&prog, DW_LNS_advance_pc); d_uleb(&prog, addr - cur_addr); cur_addr = addr;
        }
        if (file_idx != cur_file) { d_u8(&prog, DW_LNS_set_file); d_uleb(&prog, (uint64_t)file_idx); cur_file = file_idx; }
        if (e->line != cur_line) { d_u8(&prog, DW_LNS_advance_line); d_sleb(&prog, (int64_t)e->line - cur_line); cur_line = e->line; }
        if (e->col > 0) { d_u8(&prog, DW_LNS_set_column); d_uleb(&prog, (uint64_t)e->col); }
        /* Mark the first address past a prologue.  `break f` resolves to the
         * marked row, so without it a debugger guesses by decoding the
         * prologue and can stop before the frame is set up. */
        for (size_t k = 0; k < m->num_dbg_funcs; k++) {
            if (m->dbg_funcs[k].prologue_end_pc == e->pc_off &&
                m->dbg_funcs[k].end_pc > m->dbg_funcs[k].start_pc) {
                d_u8(&prog, DW_LNS_set_prologue_end);
                break;
            }
        }
        d_u8(&prog, DW_LNS_copy);
    }
    if (m->num_dbg_funcs > 0) {
        size_t max_end = 0;
        for (size_t i = 0; i < m->num_dbg_funcs; i++)
            if (m->dbg_funcs[i].end_pc > max_end) max_end = m->dbg_funcs[i].end_pc;
        uint64_t end_addr = text_base + max_end;
        if (end_addr > cur_addr) { d_u8(&prog, DW_LNS_advance_pc); d_uleb(&prog, end_addr - cur_addr); }
    }
    d_u8(&prog, 0); d_uleb(&prog, 1); d_u8(&prog, DW_LNE_end_sequence);

    uint32_t unit_length = (uint32_t)(hdr.len - 4 + prog.len);
    memcpy(hdr.data, &unit_length, 4);
    d_bytes(line, hdr.data, hdr.len);
    d_bytes(line, prog.data, prog.len);
    buffer_free(&hdr); buffer_free(&prog); free(files);
}

/* Advance the CFI program counter by `delta` bytes, picking the smallest
 * encoding.  The packed form only reaches 63. */
static void cfa_advance(Buffer *frame, size_t delta) {
    if (delta == 0) return;
    if (delta <= 63) {
        d_u8(frame, (uint8_t)(DW_CFA_advance_loc | (unsigned)delta));
    } else if (delta <= 0xff) {
        d_u8(frame, DW_CFA_advance_loc1); d_u8(frame, (uint8_t)delta);
    } else if (delta <= 0xffff) {
        d_u8(frame, DW_CFA_advance_loc2); d_u16(frame, (uint16_t)delta);
    } else {
        d_u8(frame, DW_CFA_advance_loc4); d_u32(frame, (uint32_t)delta);
    }
}

/* arm64 call-frame information.  The x86 rules below are not wrong so much
 * as about a different machine: there the return address is pushed by CALL
 * and the frame is `push %rbp; mov %rsp,%rbp`.  Here the return address
 * arrives in x30 and the prologue is `stp x29,x30,[sp,#-N]!` followed by
 * `add x29,sp,#0`, so:
 *
 *   entry:                CFA = sp + 0          (nothing pushed yet)
 *   after stp:            CFA = sp + N, x29 at CFA-N,    x30 at CFA-(N-8)
 *   after add x29,sp,#0:  CFA = x29 + N
 *
 * N is not a constant the way 16 is on x86 — it grows with the callee-saved
 * registers — which is why DebugFunc carries it.
 *
 * The other encoding difference: `DW_CFA_advance_loc` counts *instructions*
 * scaled by the CIE's code alignment factor, and every A64 instruction is
 * 4 bytes, not the 1 that x86-64 assumes. */
static void emit_debug_frame_arm64(const EmitModule *m, uint64_t text_base,
                                   Buffer *frame) {
    size_t cie_start = frame->len;
    d_u32(frame, 0);
    d_u32(frame, 0xffffffff);
    d_u8(frame, 1);
    d_u8(frame, 0);
    d_uleb(frame, 4);          /* code alignment factor */
    d_sleb(frame, -8);
    d_uleb(frame, 30);         /* x30 / LR */
    d_u8(frame, DW_CFA_def_cfa); d_uleb(frame, 31); d_uleb(frame, 0);  /* sp */
    while ((frame->len - cie_start) & 7) d_u8(frame, DW_CFA_nop);
    uint32_t cie_len = (uint32_t)(frame->len - cie_start - 4);
    memcpy(frame->data + cie_start, &cie_len, 4);

    for (size_t i = 0; i < m->num_dbg_funcs; i++) {
        const DebugFunc *f = &m->dbg_funcs[i];
        size_t fde_start = frame->len;
        d_u32(frame, 0);
        d_u32(frame, (uint32_t)cie_start);
        d_u64(frame, text_base + f->start_pc);
        d_u64(frame, f->end_pc > f->start_pc ? f->end_pc - f->start_pc : 0);

        /* Naked / frameless: keep CIE CFA (sp+0 style). Do not invent stp/mov. */
        if (f->after_push_rbp_pc > f->start_pc) {
            size_t n = f->frame_size ? f->frame_size : 16;
            size_t stp_end = f->after_push_rbp_pc - f->start_pc;
            size_t mov_end = f->after_mov_rbp_pc > f->after_push_rbp_pc
                             ? f->after_mov_rbp_pc - f->after_push_rbp_pc : 4;
            cfa_advance(frame, stp_end / 4);
            d_u8(frame, DW_CFA_def_cfa_offset); d_uleb(frame, n);
            d_u8(frame, (uint8_t)(DW_CFA_offset | 29)); d_uleb(frame, n / 8);
            d_u8(frame, (uint8_t)(DW_CFA_offset | 30)); d_uleb(frame, (n - 8) / 8);
            cfa_advance(frame, mov_end / 4);
            d_u8(frame, DW_CFA_def_cfa_register); d_uleb(frame, 29);
            if (f->num_cfa_events > 0) {
                size_t cur_pc = f->after_push_rbp_pc + mov_end;
                for (size_t ci = 0; ci < f->num_cfa_events; ci++) {
                    size_t epc = f->cfa_events[ci].pc;
                    if (epc < cur_pc || epc > f->end_pc) continue;
                    if (epc > cur_pc) {
                        cfa_advance(frame, (epc - cur_pc) / 4);
                        cur_pc = epc;
                    }
                    if (f->cfa_events[ci].cfa_off == 0) {
                        d_u8(frame, DW_CFA_def_cfa); d_uleb(frame, 31); d_uleb(frame, 0);
                        d_u8(frame, (uint8_t)(DW_CFA_restore | 29));
                        d_u8(frame, (uint8_t)(DW_CFA_restore | 30));
                    } else {
                        d_u8(frame, DW_CFA_def_cfa); d_uleb(frame, 29); d_uleb(frame, n);
                        d_u8(frame, (uint8_t)(DW_CFA_offset | 29)); d_uleb(frame, n / 8);
                        d_u8(frame, (uint8_t)(DW_CFA_offset | 30)); d_uleb(frame, (n - 8) / 8);
                    }
                }
            }
        } else if (f->num_cfa_events > 0) {
            size_t cur_pc = f->start_pc;
            for (size_t ci = 0; ci < f->num_cfa_events; ci++) {
                size_t epc = f->cfa_events[ci].pc;
                if (epc < cur_pc || epc > f->end_pc) continue;
                if (epc > cur_pc) {
                    cfa_advance(frame, (epc - cur_pc) / 4);
                    cur_pc = epc;
                }
                d_u8(frame, DW_CFA_def_cfa_offset);
                d_uleb(frame, f->cfa_events[ci].cfa_off);
                if (f->frame_size > 0) {
                    if (f->cfa_events[ci].cfa_off > 0) {
                        d_u8(frame, (uint8_t)(DW_CFA_offset | 30));
                        d_uleb(frame, f->frame_size / 8);
                    } else {
                        d_u8(frame, (uint8_t)(DW_CFA_restore | 30));
                    }
                }
            }
        }

        while ((frame->len - fde_start) & 7) d_u8(frame, DW_CFA_nop);
        uint32_t fde_len = (uint32_t)(frame->len - fde_start - 4);
        memcpy(frame->data + fde_start, &fde_len, 4);
    }
}

static void emit_debug_frame(const EmitModule *m, uint64_t text_base, Buffer *frame) {
    if (target_current()->arch == TARGET_ARCH_ARM64) {
        emit_debug_frame_arm64(m, text_base, frame);
        return;
    }
    size_t cie_start = frame->len;
    d_u32(frame, 0);
    d_u32(frame, 0xffffffff);
    d_u8(frame, 1);
    d_u8(frame, 0);
    d_uleb(frame, 1);
    d_sleb(frame, -8);
    d_uleb(frame, 16);
    d_u8(frame, DW_CFA_def_cfa); d_uleb(frame, 7); d_uleb(frame, 8);
    d_u8(frame, (uint8_t)(DW_CFA_offset | 16)); d_uleb(frame, 1);
    while ((frame->len - cie_start) & 7) d_u8(frame, DW_CFA_nop);
    uint32_t cie_len = (uint32_t)(frame->len - cie_start - 4);
    memcpy(frame->data + cie_start, &cie_len, 4);

    for (size_t i = 0; i < m->num_dbg_funcs; i++) {
        const DebugFunc *f = &m->dbg_funcs[i];
        size_t fde_start = frame->len;
        d_u32(frame, 0);
        d_u32(frame, (uint32_t)cie_start);
        d_u64(frame, text_base + f->start_pc);
        d_u64(frame, f->end_pc > f->start_pc ? f->end_pc - f->start_pc : 0);

        /* Describe the prologue one step at a time.  A debugger can stop at
         * any of these points — `break f` deliberately lands between them —
         * and a rule that only becomes true at the end of the prologue makes
         * it unwind through a frame that does not exist yet.
         *
         *   entry:              CFA = rsp + 8
         *   after push %rbp:    CFA = rsp + 16, caller's rbp at CFA-16
         *   after mov %rsp,%rbp CFA = rbp + 16
         */
        /* Naked / frameless functions never call dbg_func_frame; leave the
         * CIE default (CFA = rsp+8).  Inventing a push/mov sequence made
         * gdb unwind through a fake rbp frame (fakeos N3). */
        if (f->after_push_rbp_pc > f->start_pc) {
            size_t push_end = f->after_push_rbp_pc - f->start_pc;
            size_t mov_end = f->after_mov_rbp_pc > f->after_push_rbp_pc
                             ? f->after_mov_rbp_pc - f->after_push_rbp_pc : 3;
            cfa_advance(frame, push_end);
            d_u8(frame, DW_CFA_def_cfa_offset); d_uleb(frame, 16);
            d_u8(frame, (uint8_t)(DW_CFA_offset | 6)); d_uleb(frame, 2);
            cfa_advance(frame, mov_end);
            d_u8(frame, DW_CFA_def_cfa_register); d_uleb(frame, 6);
        } else if (f->num_cfa_events > 0) {
            size_t cur_pc = f->start_pc;
            for (size_t ci = 0; ci < f->num_cfa_events; ci++) {
                size_t epc = f->cfa_events[ci].pc;
                if (epc < cur_pc || epc > f->end_pc) continue;
                if (epc > cur_pc) {
                    cfa_advance(frame, epc - cur_pc);
                    cur_pc = epc;
                }
                d_u8(frame, DW_CFA_def_cfa_offset);
                d_uleb(frame, f->cfa_events[ci].cfa_off);
            }
        }

        while ((frame->len - fde_start) & 7) d_u8(frame, DW_CFA_nop);
        uint32_t fde_len = (uint32_t)(frame->len - fde_start - 4);
        memcpy(frame->data + fde_start, &fde_len, 4);
    }
}

static int dwarf_reg_is_caller_saved(int dreg) {
    /* AAPCS64: x0..x18 are temporary (x18 is the platform register, also
     * caller-saved) and v0..v31 are caller-saved except the low 64 bits of
     * v8..v15.  x19..x28, x29 (fp) and x30 (lr) belong to the callee, so a
     * value parked in one of them survives a call and needs no entry value. */
    if (target_current()->arch == TARGET_ARCH_ARM64) {
        if (dreg <= 18) return 1;
        if (dreg >= 64 && dreg <= 95) return !(dreg >= 72 && dreg <= 79);
        return 0;
    }
    if (dreg >= 17 && dreg <= 32) return 1; /* XMM0..15 */
    switch (dreg) {
    case 0: case 1: case 2: case 4: case 5:   /* rax rdx rcx rsi rdi */
    case 8: case 9: case 10: case 11:          /* r8..r11 */
        return 1;
    default:
        return 0;
    }
}

/* Build a location list for a parameter that (a) does not claim a caller-saved
 * register across a CALL and (b) fills the remaining function range with
 * DW_OP_entry_value so outer frames can recover the ABI arrival value. */
static void refine_param_ranges(DebugVar *out, const DebugVar *v,
                                const DebugFunc *f) {
    memset(out, 0, sizeof(*out));
    *out = *v;
    out->ranges = NULL;
    out->num_ranges = 0;
    out->cap_ranges = 0;
    out->name = v->name; /* not owned */
    out->file = v->file;
    out->sym_name = v->sym_name;
    out->type_name = v->type_name;
    out->members = v->members;

    if (v->entry_dwarf_reg < 0) {
        /* Stack-passed: existing ranges (or single loc) are CFA-stable. */
        if (v->num_ranges > 0) {
            out->ranges = xmalloc(v->num_ranges * sizeof(DebugLocRange));
            memcpy(out->ranges, v->ranges, v->num_ranges * sizeof(DebugLocRange));
            out->num_ranges = v->num_ranges;
            out->cap_ranges = v->num_ranges;
        }
        return;
    }

    /* Clip caller-saved register ranges at the next call in this function. */
    DebugLocRange *clipped = NULL;
    size_t nclipped = 0, cclipped = 0;
    for (size_t i = 0; i < v->num_ranges; i++) {
        DebugLocRange r = v->ranges[i];
        if (r.loc_kind == DBG_LOC_REG && dwarf_reg_is_caller_saved(r.dwarf_reg)) {
            for (size_t c = 0; c < f->num_call_sites; c++) {
                size_t cp = f->call_sites[c].call_pc;
                if (cp > r.pc_start && cp < r.pc_end) {
                    r.pc_end = cp;
                    break;
                }
            }
        }
        if (r.pc_end <= r.pc_start) continue;
        if (nclipped >= cclipped) {
            cclipped = cclipped ? cclipped * 2 : 4;
            clipped = realloc(clipped, cclipped * sizeof(DebugLocRange));
        }
        clipped[nclipped++] = r;
    }

    /* Also keep a single-location home as a range over the whole function when
     * there was no loclist — but still clip at calls if caller-saved. */
    if (nclipped == 0 && v->loc_kind != DBG_LOC_NONE && v->num_ranges == 0) {
        DebugLocRange r;
        r.pc_start = f->start_pc;
        r.pc_end = f->end_pc;
        r.loc_kind = v->loc_kind;
        r.rbp_offset = v->rbp_offset;
        r.dwarf_reg = v->dwarf_reg;
        r.const_imm = v->const_imm;
        if (r.loc_kind == DBG_LOC_REG && dwarf_reg_is_caller_saved(r.dwarf_reg)) {
            for (size_t c = 0; c < f->num_call_sites; c++) {
                size_t cp = f->call_sites[c].call_pc;
                if (cp > r.pc_start && cp < r.pc_end) {
                    r.pc_end = cp;
                    break;
                }
            }
        }
        if (r.pc_end > r.pc_start) {
            clipped = realloc(clipped, sizeof(DebugLocRange));
            clipped[0] = r;
            nclipped = 1;
        }
    }

    /* Fill [start_pc, end_pc) gaps with entry_value. */
    size_t cursor = f->start_pc;
    for (size_t i = 0; i < nclipped; i++) {
        if (clipped[i].pc_start > cursor) {
            if (out->num_ranges >= out->cap_ranges) {
                out->cap_ranges = out->cap_ranges ? out->cap_ranges * 2 : 4;
                out->ranges = realloc(out->ranges,
                                      out->cap_ranges * sizeof(DebugLocRange));
            }
            DebugLocRange *er = &out->ranges[out->num_ranges++];
            er->pc_start = cursor;
            er->pc_end = clipped[i].pc_start;
            er->loc_kind = DBG_LOC_ENTRY_VALUE;
            er->rbp_offset = 0;
            er->dwarf_reg = v->entry_dwarf_reg;
            er->const_imm = 0;
        }
        if (out->num_ranges >= out->cap_ranges) {
            out->cap_ranges = out->cap_ranges ? out->cap_ranges * 2 : 4;
            out->ranges = realloc(out->ranges,
                                  out->cap_ranges * sizeof(DebugLocRange));
        }
        out->ranges[out->num_ranges++] = clipped[i];
        if (clipped[i].pc_end > cursor) cursor = clipped[i].pc_end;
    }
    if (cursor < f->end_pc) {
        if (out->num_ranges >= out->cap_ranges) {
            out->cap_ranges = out->cap_ranges ? out->cap_ranges * 2 : 4;
            out->ranges = realloc(out->ranges,
                                  out->cap_ranges * sizeof(DebugLocRange));
        }
        DebugLocRange *er = &out->ranges[out->num_ranges++];
        er->pc_start = cursor;
        er->pc_end = f->end_pc;
        er->loc_kind = DBG_LOC_ENTRY_VALUE;
        er->rbp_offset = 0;
        er->dwarf_reg = v->entry_dwarf_reg;
        er->const_imm = 0;
    }
    free(clipped);
    /* Prefer the loclist form. */
    out->loc_kind = DBG_LOC_NONE;
}

/* DWARF register number of the frame pointer the current target's backend
 * lays its frames out around: rbp (6) on x86-64, x29 (29) on arm64.  The two
 * name their frame slots from different anchors, so a frame base that picks
 * the wrong one makes every variable read the wrong address. */
static int dbg_frame_reg(void) {
    return target_current()->arch == TARGET_ARCH_ARM64 ? 29 : 6;
}

void debug_emit_dwarf(const EmitModule *m, uint64_t text_base_vaddr,
                      Buffer *debug_abbrev, Buffer *debug_info,
                      Buffer *debug_str, Buffer *debug_line,
                      Buffer *debug_frame, Buffer *debug_loc,
                      const uint64_t *sec_vaddr) {
    emit_abbrevs(debug_abbrev);
    Strtab strs; strtab_init(&strs);
    uint32_t tu_name = strtab_add(&strs, m->dbg_tu_name ? m->dbg_tu_name : "unknown.c");
    uint32_t comp_dir = strtab_add(&strs, ".");

    uint64_t low_pc = text_base_vaddr;
    uint64_t high_len = m->text.len;
    if (m->num_dbg_funcs > 0) {
        size_t max_end = 0, min_start = m->dbg_funcs[0].start_pc;
        for (size_t i = 0; i < m->num_dbg_funcs; i++) {
            if (m->dbg_funcs[i].start_pc < min_start) min_start = m->dbg_funcs[i].start_pc;
            if (m->dbg_funcs[i].end_pc > max_end) max_end = m->dbg_funcs[i].end_pc;
        }
        low_pc = text_base_vaddr + min_start;
        high_len = max_end > min_start ? max_end - min_start : m->text.len;
    }

    size_t info_len_off = debug_info->len;
    d_u32(debug_info, 0);
    d_u16(debug_info, 4);
    d_u32(debug_info, 0);
    d_u8(debug_info, 8);

    TypeDieCache tcache; memset(&tcache, 0, sizeof(tcache));
    d_uleb(debug_info, 1);
    d_u32(debug_info, tu_name);
    d_u32(debug_info, comp_dir);
    d_u8(debug_info, DW_LANG_C99);
    d_u64(debug_info, low_pc);
    d_u64(debug_info, high_len);
    d_u32(debug_info, 0);
    (void)type_die_get(&tcache, debug_info, DBG_TY_INT, 4, 0, 0);

    for (size_t gi = 0; gi < m->num_dbg_globals; gi++) {
        const DebugVar *v = &m->dbg_globals[gi];
        uint32_t ty = type_for_var(&tcache, debug_info, v);
        uint32_t nm = strtab_add(&strs, v->name ? v->name : "");
        d_uleb(debug_info, 10);
        d_u32(debug_info, nm);
        d_u32(debug_info, ty);
        emit_location_expr(debug_info, v, m, text_base_vaddr, sec_vaddr);
    }

    /* Map function name → DIE offset (relative to CU info start) for
     * DW_AT_call_origin. */
    typedef struct { char *name; uint32_t off; } FuncDieRef;
    FuncDieRef *frefs = NULL;
    size_t nfrefs = 0, cfrefs = 0;

    for (size_t fi = 0; fi < m->num_dbg_funcs; fi++) {
        const DebugFunc *f = &m->dbg_funcs[fi];
        uint32_t nm = strtab_add(&strs, f->name ? f->name : "");
        uint32_t func_die_off = (uint32_t)(debug_info->len - info_len_off);
        if (f->name && f->name[0]) {
            if (nfrefs >= cfrefs) {
                cfrefs = cfrefs ? cfrefs * 2 : 8;
                frefs = realloc(frefs, cfrefs * sizeof(FuncDieRef));
            }
            frefs[nfrefs].name = f->name;
            frefs[nfrefs].off = func_die_off;
            nfrefs++;
        }
        d_uleb(debug_info, 7);
        d_u32(debug_info, nm);
        d_u64(debug_info, text_base_vaddr + f->start_pc);
        d_u64(debug_info, f->end_pc >= f->start_pc ? f->end_pc - f->start_pc : 0);
        /* DW_AT_frame_base: rbp/x29 when a real prologue ran; rsp/sp for
         * naked / frameless (fakeos N3 — syscall_entry / isr stubs). */
        { Buffer expr; buffer_init(&expr);
          int fr = dbg_frame_reg();
          if (!(f->after_push_rbp_pc > f->start_pc))
              fr = (target_current()->arch == TARGET_ARCH_ARM64) ? 31 : 7; /* sp/rsp */
          d_u8(&expr, DW_OP_reg0 + fr);
          d_uleb(debug_info, expr.len); d_bytes(debug_info, expr.data, expr.len); buffer_free(&expr); }
        for (size_t vi = 0; vi < f->num_vars; vi++) {
            const DebugVar *v = &f->vars[vi];
            uint32_t ty = type_for_var(&tcache, debug_info, v);
            uint32_t vnm = strtab_add(&strs, v->name ? v->name : "");
            int is_param = v->kind == DBG_VAR_PARAM;
            DebugVar refined;
            const DebugVar *use = v;
            int free_refined = 0;
            if (is_param && v->entry_dwarf_reg >= 0) {
                refine_param_ranges(&refined, v, f);
                use = &refined;
                free_refined = 1;
            }
            if (use->num_ranges > 0) {
                uint32_t loc_off = emit_loclist(debug_loc, use, text_base_vaddr);
                d_uleb(debug_info, is_param ? 11 : 12);
                d_u32(debug_info, vnm);
                d_u32(debug_info, ty);
                d_u32(debug_info, loc_off);
            } else {
                d_uleb(debug_info, is_param ? 8 : 9);
                d_u32(debug_info, vnm);
                d_u32(debug_info, ty);
                emit_location_expr(debug_info, use, m, text_base_vaddr, sec_vaddr);
            }
            if (free_refined) free(refined.ranges);
        }
        for (size_t ci = 0; ci < f->num_call_sites; ci++) {
            const DebugCallSite *cs = &f->call_sites[ci];
            uint32_t origin = func_die_off; /* default: self (recursion) */
            if (cs->callee_name) {
                for (size_t r = 0; r < nfrefs; r++) {
                    if (strcmp(frefs[r].name, cs->callee_name) == 0) {
                        origin = frefs[r].off;
                        break;
                    }
                }
                /* Callee may be a later function in this CU — leave a self
                 * origin for now; gdb mainly keys off call_return_pc. */
            }
            d_uleb(debug_info, 15);
            d_u64(debug_info, text_base_vaddr + cs->return_pc);
            d_u32(debug_info, origin);
            for (size_t pi = 0; pi < cs->num_params; pi++) {
                const DebugCallSiteParam *cp = &cs->params[pi];
                d_uleb(debug_info, 16);
                Buffer loc; buffer_init(&loc);
                if (cp->dwarf_reg >= 0 && cp->dwarf_reg <= 31)
                    d_u8(&loc, (uint8_t)(DW_OP_reg0 + cp->dwarf_reg));
                else { d_u8(&loc, DW_OP_regx); d_uleb(&loc, (uint64_t)cp->dwarf_reg); }
                d_uleb(debug_info, loc.len);
                d_bytes(debug_info, loc.data, loc.len);
                buffer_free(&loc);
                d_uleb(debug_info, cp->value_expr_len);
                if (cp->value_expr_len)
                    d_bytes(debug_info, cp->value_expr, cp->value_expr_len);
            }
            d_u8(debug_info, 0); /* end call_site children */
        }
        d_u8(debug_info, 0);
    }
    free(frefs);
    d_u8(debug_info, 0);
    uint32_t info_len = (uint32_t)(debug_info->len - info_len_off - 4);
    memcpy(debug_info->data + info_len_off, &info_len, 4);

    d_bytes(debug_str, strs.buf.data, strs.buf.len);
    strtab_free(&strs);
    for (size_t i = 0; i < tcache.len; i++) free(tcache.data[i].type_name);
    free(tcache.data);
    emit_debug_line(m, text_base_vaddr, debug_line);
    emit_debug_frame(m, text_base_vaddr, debug_frame);
}
