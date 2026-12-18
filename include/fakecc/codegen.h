#ifndef FAKECC_CODEGEN_H
#define FAKECC_CODEGEN_H

#include "fakecc/emit.h"
#include "fakecc/ir.h"

/* Generate x86-64 machine code from IR into out.
 * When `want_debug` is non-zero, records PC↔line mappings and variable
 * locations on `out` for later DWARF emission. */
void codegen(const IRModule *ir, EmitModule *out, int want_debug);

/* x86_64 code model (-mcmodel=).  0 = small (default), 1 = kernel
 * (negative 2GiB / higher-half). */
void codegen_set_code_model(int kernel);
int  codegen_code_model_is_kernel(void);
void codegen_set_o1_mode(int on);
int  codegen_is_o1_mode(void);
/* GCC -fauto-inc-dec / -fno-auto-inc-dec control:
 *   mode < 0: default (enabled when opt_level >= 1)
 *   mode == 0: force disabled
 *   mode > 0: force enabled */
void codegen_set_auto_inc_dec(int mode);
int  codegen_auto_inc_dec_enabled(void);

#endif /* FAKECC_CODEGEN_H */
