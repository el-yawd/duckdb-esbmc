// ESBMC harness: verify DuckDB's signed integer multiplication overflow-check
// kernel across int8/int16/int32.
//
// Carved-out copy of the kernel (ESBMC cannot parse DuckDB's full include
// graph). Keep the logic identical to the source:
//     src/function/scalar/operator/multiply.cpp:129  (OverflowCheckedMultiply)
//     src/function/scalar/operator/multiply.cpp:177-188  (int8/int16/int32)
// DuckDB's NumericLimits<T> is replaced by std::numeric_limits<T> here.

#include <cassert>
#include <cstdint>
#include <limits>

// --- kernel under test (mirror of OverflowCheckedMultiply::Operation) ---
template <class SRCTYPE, class UTYPE>
static bool OverflowCheckedMultiply(SRCTYPE left, SRCTYPE right, SRCTYPE &result) {
	UTYPE uresult = UTYPE(left) * UTYPE(right);
	if (uresult < std::numeric_limits<SRCTYPE>::min() || uresult > std::numeric_limits<SRCTYPE>::max()) {
		return false;
	}
	result = SRCTYPE(uresult);
	return true;
}

// int64_t is a strictly wider exact type for every SRCTYPE below (max product
// int32*int32 < 2^62), so it serves as an implementation-independent oracle.
template <class SRCTYPE, class UTYPE>
static void check_mul(SRCTYPE a, SRCTYPE b) {
	SRCTYPE result;
	bool ok = OverflowCheckedMultiply<SRCTYPE, UTYPE>(a, b, result);

	int64_t ref = static_cast<int64_t>(a) * static_cast<int64_t>(b);
	bool in_range = ref >= static_cast<int64_t>(std::numeric_limits<SRCTYPE>::min()) &&
	                ref <= static_cast<int64_t>(std::numeric_limits<SRCTYPE>::max());

	assert(ok == in_range);              // overflow detection is exact
	if (ok) {
		assert(static_cast<int64_t>(result) == ref); // result is the true product
	}
}

// ESBMC models any function named nondet_* as a fresh unconstrained value.
extern "C" int8_t nondet_int8t();
extern "C" int16_t nondet_int16t();
extern "C" int32_t nondet_int32t();

int main() {
	check_mul<int8_t, int16_t>(nondet_int8t(), nondet_int8t());
	check_mul<int16_t, int32_t>(nondet_int16t(), nondet_int16t());
	check_mul<int32_t, int64_t>(nondet_int32t(), nondet_int32t());
	return 0;
}
