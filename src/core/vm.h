/* ============================================================
   SUB Language Bytecode Virtual Machine
   Computed-goto stack VM with superinstructions, inline property
   caches, and zero-allocation call frames.
   ============================================================ */

#ifndef SUB_VM_H
#define SUB_VM_H

#include "interpreter.h"

/* Attempt to compile and execute `ast` on the bytecode VM.
   Returns:
     1  if the program was executed by the VM (check `*exit_code_out` for 0/1)
     0  if the AST uses a feature reserved for the tree-walking interpreter
        (e.g. `why` provenance, `try`/`catch`/`throw`, nested closures),
        signalling the caller to fall back cleanly to `eval()`. */
int vm_try_execute(ASTNode *ast, int *exit_code_out);

/* Enable or disable the bytecode VM (enabled by default). */
void vm_set_enabled(int enabled);

/* ---- Runtime bridge helpers exposed by interpreter.c ---- */
void   interp_val_free(SubVal v);
SubVal interp_val_copy(SubVal v);
SubVal interp_make_array(void);
SubVal interp_make_object(void);
void   interp_array_push(SubArray *arr, SubVal item);
SubVal interp_array_pop(SubArray *arr);
void   interp_object_set(SubObject *obj, const char *key, SubVal val);
SubVal interp_object_get(SubObject *obj, const char *key);
int    interp_object_find(const SubObject *obj, const char *key);
SubVal interp_val_to_str(SubVal v);
void   interp_print_val(SubVal v);
int    interp_is_truthy(SubVal v);
int    interp_values_equal(SubVal a, SubVal b);
SubVal interp_to_number(SubVal v);
void   interp_runtime_error_msg(const char *msg);
SubVal interp_call_builtin_vals(const char *name, SubVal *args, int argc);
SubVal interp_call_method_vals(SubVal receiver, const char *method,
                               SubVal *args, int argc);

#endif /* SUB_VM_H */
