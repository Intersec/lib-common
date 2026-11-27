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

## Return values

- A function that can fail returns an `int`: 0 or more on success, a
  negative value (usually -1) on error. This is the default, and it
  works with `RETHROW` and the `THROW_ERR_*` macros.
- Return a `bool` only if the name asks a yes/no question (`is_*`,
  `has_*`, or a name that clearly answers yes or no). A "get" or a
  "check" that can fail returns an `int`, not a `bool`.
- Return a pointer only if that pointer is the single result. `NULL`
  then means an error.

```c
static bool res_get_ids(...); /* bad: false when it cannot get the ids */
static int res_get_ids(...);  /* good: -1 on error, 0 on success */
```

## Parameter order

The object that the function works on (`this` in C++) comes first.
Then come the context parameters: the `mem_pool_t *` that the function
allocates in, then the `iop_env_t *`. Then come the pure inputs, then
the in-out parameters, then the pure outputs.

In `mp_*` and `sb_*` functions, the pool or the `sb_t *` is `this`, so it
comes first. In other functions, an `sb_t *` output (such as an error
buffer) comes last.

```c
int foo_add_id(foo_t *foo, res_t *res, int id); /* bad: res is in-out */
int foo_add_id(foo_t *foo, int id, res_t *res); /* good */
int iop_xunpack(void *xp, mem_pool_t *mp, const iop_struct_t *st, void *out);
```

## Doxygen comments

- `\p` and `\ref` work only in a Doxygen comment, opened with `/**`. If
  a `/*` comment uses them, make it `/**`.
- The first sentence is the short description, on one short line. The
  details go in the long description, after a blank ` *` line.
- Mark a parameter with `\p name`, and another function with
  `\ref name` (no parentheses).
- Keep `\ref` and its name on the same line when you rewrap a comment:
  clang-format can wrap between them.

```c
/** Get the identifiers of an answer entry.
 *
 * \p ids is indexed by the type of the identifiers. See
 * \ref other_function.
 *
 * Return -1 if ..., 0 otherwise.
 */
```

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
