---
name: is-coding-rules-c
description: C/blk coding rules for the Intersec codebase. Load before writing or reviewing C or blk code.
---

# Intersec C Coding Rules

## Error-handling macros (`core/macros.h`)

```c
RETHROW(e)             /* if (e < 0) return e;        */
RETHROW_P(e)           /* if (e == NULL) return NULL; */
THROW_ERR_UNLESS(cond) /* if (!(cond)) return -1;     */
THROW_FALSE_IF(cond)   /* if (cond) return false;     */
```

`RETHROW` / `RETHROW_P` are expressions that evaluate to `e` on success, so
use them inline: `x = RETHROW(foo());`.

Use these instead of explicit `if` checks when no cleanup is needed before
returning. When cleanup is required, use explicit `if` + `goto` cleanup,
or the `defer` macro (see `core/macros.h`).

## Hash tables

The walk order of a `qh_t` or a `qm_t` is not the insertion order, and
it changes when the hash function changes. If you hash or compare a
value built from a qhash walk (`iop_hash_sha256()`, a reference file),
sort its arrays first (`dsort32()`, `dsort64()`, `qv_sort()`).

## Forbidden functions

- Memory: `malloc`, `free`, `realloc`, `calloc`, `alloca` — use
  `p_new`/`p_delete`/`p_realloc` (heap) or the `mp_*` pool
  equivalents.
- Strings: `strncpy`, `strcpy`, `strcat`, `sprintf`, `gets`, `strtok`
  — no single replacement; pick per context: `sb_t` builder
  (`sb_add*`, `sb_addf`), `pstream_t` reader, or `snprintf` for
  bounded writes into a plain buffer.
- Random numbers: never write your own generator. Use `rand32()`,
  `rand64()`, `rand_range()` or `rand_ranged()` (`core/stdlib.h`).
  If an attacker must not predict the value (token, salt, nonce), use
  `crypto_rand_bytes()` or `crypto_strrand()`.

## `t_scope`

A function that calls a `t_` function declares `t_scope`, unless its
own name starts with `t_`. The `t_` prefix means that the function
returns memory on the t_stack to its caller, so the caller's
`t_scope` frees it. The `t-scope-check` rule of ast-grep refuses the
commit if `t_scope` is missing.

Declare `t_scope` in the deepest block that holds the `t_` calls, not
always at the top of the function. If a loop allocates at each
iteration, put `t_scope` in the loop body: each iteration then frees
its memory.
