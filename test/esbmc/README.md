# Formally verifying DuckDB scalar kernels with ESBMC

An exploration of using [ESBMC](https://github.com/esbmc/esbmc) (Efficient
SMT-Based Bounded Model Checker) to *formally verify* DuckDB's scalar-function
kernels, rather than testing them on example inputs.

Where sqllogictest checks a handful of concrete cases, a bounded model checker
explores **all** inputs symbolically: for a given property it either proves the
property holds for every input or returns a concrete counterexample.

This document records both **what currently works** and — more importantly for
discussion — the **limitations that prevent verifying DuckDB's real code
directly**, and the **approaches considered** to get around them.

- Environment used for this investigation: ESBMC 8.3.0, x86_64 Linux, GCC 16.1.1
  (the only C++ standard library available on the machine), solver Bitwuzla.

---

## 1. What works today: verified kernels (proof of concept)

Three harnesses currently pass, each proving a property for the **entire** input
space (not a sample):

| Harness | Kernel | Widths | Result |
|---|---|---|---|
| `add_int.cpp` | signed integer addition overflow check | int8/int16/int32 | `VERIFICATION SUCCESSFUL` |
| `subtract_int.cpp` | signed integer subtraction overflow check | int8/int16/int32 | `VERIFICATION SUCCESSFUL` |
| `multiply_int.cpp` | signed integer multiplication overflow check | int8/int16/int32 | `VERIFICATION SUCCESSFUL` |

Each harness mirrors DuckDB's `OverflowCheckedAddition` /
`OverflowCheckedSubtract` / `OverflowCheckedMultiply` kernels
(`src/function/scalar/operator/{add,subtract,multiply}.cpp`) and checks two
properties against an **independent reference oracle** computed in a strictly
wider exact type (`int64_t`):

1. **Exact overflow detection** — the kernel returns "ok" iff the true
   mathematical result fits in the destination type (no false accept/reject).
2. **Correct result** — when accepted, the returned value equals the true result.

Using a *wider-type oracle* (rather than re-deriving the same arithmetic) means
ESBMC checks the kernel against the mathematical definition, so it would catch a
wrong comparison operator, a too-narrow widening type, or an off-by-one in the
limits.

### Running

```sh
sh test/esbmc/run.sh                                          # all harnesses
esbmc test/esbmc/add_int.cpp --overflow-check --std c++17     # one harness
```

`--overflow-check` additionally proves the kernel's own widening arithmetic
never overflows. A multiplication harness over full-range `int32` is the
heaviest for the SMT solver (seconds, not milliseconds).

### Reading a counterexample / confirming the checker is not vacuous

On failure ESBMC prints `VERIFICATION FAILED` and a trace assigning concrete
values to the nondeterministic inputs — a reproducible bug witness. To confirm a
harness genuinely catches bugs, temporarily break the kernel (e.g. narrow the
widening `UTYPE` to `int16_t`, or flip `<` to `<=` in the range check) and re-run;
ESBMC reports `VERIFICATION FAILED` with a counterexample. Revert afterwards.

---

## 2. The central limitation: these are *carved-out copies*, not DuckDB's code

The harnesses above contain a **copy** of the kernel logic, with
`std::numeric_limits` substituted for DuckDB's `NumericLimits`. They prove the
*algorithm* correct, but they do **not** verify the code that actually ships in
the DuckDB binary. Two distinct problems make verifying the real code hard, and
both are worth understanding because they shape what is realistically achievable.

### 2a. The logic we most want to check lives out-of-line in `.cpp` files

The interesting kernels — the integer overflow checks — are **not** header-only.
`OverflowCheckedAddition` sits in an anonymous namespace inside
`src/function/scalar/operator/add.cpp`, and the public
`TryAddOperator::Operation<int32_t,...>` is an explicit specialization defined in
that same `.cpp`. To verify *that exact code*, ESBMC must compile `add.cpp`,
which `#include`s `value.hpp`, `date.hpp`, `interval.hpp`, `timestamp.hpp`,
`hugeint.hpp`, `uhugeint.hpp` — effectively the whole DuckDB common layer.

Header-only kernels (e.g. `comparison_operators.hpp`, generic arithmetic,
`numeric_cast.hpp`) keep their logic in the header, but they *still* include the
same heavy infrastructure (see below).

### 2b. One header — `types.hpp` — blocks the whole approach

Every kernel header transitively includes `duckdb/common/types.hpp`, which is the
nexus of DuckDB's common infrastructure:

```
types.hpp ─┬─ constants.hpp ── string.hpp ─────────── <sstream>
           ├─ optional_ptr.hpp ── shared_ptr.hpp ───── std::atomic
           ├─ cast_helpers.hpp ── fmt (constexpr data tables)
           ├─ vector.hpp / helper.hpp / identifier.hpp
```

None of this (smart pointers, atomics, string streams, the `fmt` formatting
library) is used by integer arithmetic — but it is *parsed and translated*
because it is pulled in transitively. And it is exactly this infrastructure that
exceeds ESBMC's current capabilities, in two different ways depending on which
C++ standard library ESBMC is told to use.

#### Path A — ESBMC's built-in "abstract" C++ models (the default)

ESBMC ships its own simplified operational models of the STL. These models are
**incomplete** for a codebase this size. Parsing fails on missing symbols,
including:

- `std::basic_stringstream` (only `istringstream` is modelled) — from `string.hpp`
- `std::add_lvalue_reference`, `std::memory_order` — from `shared_ptr`/`<atomic>`
- `std::shared_ptr`, `std::make_shared`, `std::hash`
- `std::string`'s `operator+` overloads

Making this path work would mean re-implementing large parts of the C++ standard
library inside a shim — effectively maintaining a second STL.

#### Path B — the real system STL (`--no-abstracted-cpp-includes --no-library`)

With the right flags ESBMC uses the real headers and **parses the entire DuckDB
type graph successfully**. The flags that get this far:

```sh
esbmc harness.cpp \
  -I src/include -I third_party/fmt/include \
  --std c++17 \
  --no-abstracted-cpp-includes \   # use real libstdc++ instead of ESBMC's models
  --no-library                     # drop ESBMC's C models that clash with glibc
```

Parsing succeeds — but ESBMC's **GOTO converter** (the stage that lowers C++ into
its internal representation) then crashes on constructs in the infrastructure:

- `ERROR: Unknown Atomic expression __atomic_test_and_set`
  — from `std::atomic` / `std::atomic_flag`, reached via DuckDB's `shared_ptr`.
- `ERROR: Unsupported initializer in get_function_body`
  — from `fmt`'s `constexpr` static data tables, reached via `cast_helpers.hpp`.

These are limitations of ESBMC's translation of real-world C++ (atomics built on
compiler intrinsics, and certain `constexpr` static initializers), not of the
arithmetic under test.

A complicating factor specific to this machine: the only C++ standard library
installed is **GCC 16.1.1**, whose headers are very new and lean heavily on
compiler builtins and C++20/23 machinery. There is no older libstdc++ or libc++
to fall back to, which removes the usual escape hatch of pointing ESBMC at a
toolchain it digests more easily.

### Summary of the wall

| Frontend | How far it gets | Blocker |
|---|---|---|
| Abstract C++ models | parse error | ESBMC's STL models are incomplete (no `shared_ptr`, `make_shared`, `basic_stringstream`, `memory_order`, …) |
| Real STL (GCC 16) | parses fully, fails in conversion | converter cannot translate `std::atomic` builtins and `fmt` `constexpr` initializers |

In both cases the obstacle is DuckDB's monolithic infrastructure headers meeting
ESBMC's frontend/converter limits — **never the arithmetic kernel itself**.

---

## 3. Approaches considered

| # | Approach | Tests real code? | Effort | Risk / caveat |
|---|---|---|---|---|
| 1 | **Carved-out kernels** (current) | No — a faithful copy | Low | Can silently drift from source; only the *algorithm* is verified |
| 2 | **Slim infra-shim layer** — shadow only the heavy infra headers (`types.hpp` + a few leaves) with minimal stand-ins, placed first on the include path, so real *header-only* kernels compile | Yes, for header-only kernels (comparison, generic arithmetic, casts) | Medium–High | Building/maintaining a slim parallel `types.hpp` etc.; risk of the shim graph spiralling. Cannot reach out-of-line `.cpp` kernels |
| 3 | **Real STL + converter-dodging shims** — shadow `<atomic>` (trivial single-threaded) and `fmt` to get ESBMC's converter past its crashes, then compile actual `.cpp` files | Yes, including out-of-line kernels (the real overflow checks) | High | Fragile (fights ESBMC converter bugs); globally shadowing `<atomic>` can destabilise libstdc++ internals |
| 4 | **Carve-out + drift guard** — keep the fast self-contained harnesses but add an automated check that re-extracts the kernel from source and diffs it against the harness, failing on divergence | No (copy), but divergence becomes impossible to miss | Low | Pragmatic; still not "real headers" |
| 5 | **Preprocess the TU first** (`-E` with DuckDB's include paths) then feed ESBMC one self-contained file | Yes | Medium | Does not help — the preprocessed file still contains the atomic/`fmt` constructs the converter rejects |

### Observations for discussion

- The carve-out (#1) is, in fact, the conventional way library functions are
  model-checked: BMC tools are typically pointed at small, self-contained
  translation units, not whole application header graphs. Its real weakness is
  *maintenance* (drift), which #4 addresses directly.
- A general "just include the real headers" workflow is blocked less by the
  database logic than by **DuckDB's choice to centralise smart pointers, string
  utilities, and `fmt` formatting into a single widely-included `types.hpp`**.
  Anything that includes a DuckDB type pays for all of it.
- The most faithful result (#3) depends on ESBMC tolerating atomics and certain
  `constexpr` initializers. Whether that is achievable is an empirical ESBMC
  question; a contributing patch upstream (atomic builtins / `constexpr` static
  initializers in the converter) would be the principled fix and would benefit
  any project of this size.

---

## 4. Reproducing the investigation

```sh
# 1. A harness including the real header parses but the converter crashes:
cat > /tmp/h_add.cpp <<'EOF'
#include "duckdb/common/operator/add.hpp"
extern "C" int nondet_int();
int main() {
    int32_t a = nondet_int(), b = nondet_int(), r;
    return duckdb::TryAddOperator::Operation<int32_t,int32_t,int32_t>(a,b,r) ? 0 : 1;
}
EOF

# Real-STL path: parses the full DuckDB type graph, then fails in conversion.
esbmc /tmp/h_add.cpp \
  -I src/include -I third_party/fmt/include \
  --std c++17 --no-abstracted-cpp-includes --no-library
# -> Parsing ... Converting ... ERROR: Unsupported initializer in get_function_body

# Default (abstract-models) path: fails earlier, in parsing, on missing STL symbols.
esbmc /tmp/h_add.cpp -I src/include -I third_party/fmt/include --std c++17
# -> error: no member named 'basic_stringstream' ... (and others)
```

The passing, carved-out harnesses in this directory are the contrast: small,
self-contained, and fully verified.
