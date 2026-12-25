#include "Features/Tas/Determinism/Internal.hpp"

#ifdef _WIN32

#	include "Features/Tas/Determinism/IntelRecipSites.hpp"
#	include "Features/Tas/Determinism/IntelRecipTables.hpp"
#	include "Modules/Console.hpp"
#	include "Utils/Memory.hpp"

#	include <algorithm>
#	include <cstring>
#	include <windows.h>

// rsqrtss, rsqrtps, rcpss and rcpps only return approximations, and Intel and AMD CPUs return different ones. With the
// cvar on, these instructions of the game's DLLs return an Intel CPU's results on every CPU.
//
// The instructions are 3 or 4 bytes long, too short for a 5-byte jump or call. So the first byte of each one
// (IntelRecipSites.hpp) is replaced with HLT, which raises an exception. The exception handler looks the result up
// (IntelRecipTables.hpp), writes it to the thread's registers and skips the instruction.

static constexpr uint32_t SIGN_BIT = 0x80000000;
static constexpr uint32_t QUIET_NAN_BIT = 0x400000;
static constexpr uint32_t INFINITY_BITS = 0x7f800000;
static constexpr uint32_t DEFAULT_NAN = 0xffc00000;
static constexpr uint32_t EXPONENT_MAX = 0xff;  // infinity or NaN
static constexpr int EXPONENT_BIAS = 127;
static constexpr int MANTISSA_BITS = 23;

static uint32_t intelRsqrt(uint32_t bits) {
	uint32_t sign = bits & SIGN_BIT;
	uint32_t exponent = (bits >> MANTISSA_BITS) & 0xff;
	uint32_t mantissa = bits & 0x7fffff;

	if (exponent == EXPONENT_MAX) {
		if (mantissa) return bits | QUIET_NAN_BIT;
		return sign ? DEFAULT_NAN : 0;
	}
	if (exponent == 0) return sign | INFINITY_BITS;  // zero, and denormals count as zero
	if (sign) return DEFAULT_NAN;

	// x = 1.mantissa * 2^odd * 4^half
	int e = (int)exponent - EXPONENT_BIAS;
	int odd = e & 1;
	int half = (e - odd) / 2;
	return INTEL_RSQRT[odd][mantissa >> (MANTISSA_BITS - INTEL_RSQRT_BITS)] - ((uint32_t)half << MANTISSA_BITS);
}

static uint32_t intelRcp(uint32_t bits) {
	uint32_t sign = bits & SIGN_BIT;
	uint32_t exponent = (bits >> MANTISSA_BITS) & 0xff;
	uint32_t mantissa = bits & 0x7fffff;

	if (exponent == EXPONENT_MAX) {
		if (mantissa) return bits | QUIET_NAN_BIT;
		return sign;
	}
	if (exponent == 0) return sign | INFINITY_BITS;  // zero, and denormals count as zero

	uint32_t result = INTEL_RCP[mantissa >> (MANTISSA_BITS - INTEL_RCP_BITS)];
	int resultExponent = (int)(result >> MANTISSA_BITS) - ((int)exponent - EXPONENT_BIAS);
	if (resultExponent > 254) return sign | INFINITY_BITS;
	if (resultExponent < 1) return sign;
	return sign | ((uint32_t)resultExponent << MANTISSA_BITS) | (result & 0x7fffff);
}

struct PatchedSite {
	uintptr_t addr;
	const RecipSite *site;
};

static constexpr int NUM_SITES = sizeof RECIP_SITES / sizeof *RECIP_SITES;
static constexpr int NUM_MODULES = sizeof RECIP_MODULES / sizeof *RECIP_MODULES;

static PatchedSite g_patched[NUM_SITES];  // sorted by address
static int g_numPatched;
static bool g_enabled;
static void *g_exceptionHandler;

static LONG CALLBACK onException(EXCEPTION_POINTERS *info) {
	if (info->ExceptionRecord->ExceptionCode != EXCEPTION_PRIV_INSTRUCTION) return EXCEPTION_CONTINUE_SEARCH;

	uintptr_t addr = (uintptr_t)info->ExceptionRecord->ExceptionAddress;
	auto end = g_patched + g_numPatched;
	auto patched = std::lower_bound(g_patched, end, addr, [](const PatchedSite &a, uintptr_t b) { return a.addr < b; });
	if (patched == end || patched->addr != addr) return EXCEPTION_CONTINUE_SEARCH;

	CONTEXT *ctx = info->ContextRecord;
	if ((ctx->ContextFlags & CONTEXT_EXTENDED_REGISTERS) != CONTEXT_EXTENDED_REGISTERS) return EXCEPTION_CONTINUE_SEARCH;

	// [F3] 0F 52/53 modrm: F3 = one float instead of four, 52 = rsqrt, 53 = rcp
	const uint8_t *bytes = patched->site->bytes;
	bool scalar = bytes[0] == 0xF3;
	bool rsqrt = bytes[scalar + 1] == 0x52;
	uint8_t modrm = bytes[scalar + 2];
	uint8_t *xmm = ctx->ExtendedRegisters + 160;  // XMM0 to XMM7, 16 bytes each

	const uint8_t *src;
	if (modrm >> 6 == 3) {
		src = xmm + 16 * (modrm & 7);
	} else {  // [reg], the only memory operand the sites have
		const DWORD regs[8] = {ctx->Eax, ctx->Ecx, ctx->Edx, ctx->Ebx, 0, 0, ctx->Esi, ctx->Edi};
		src = (const uint8_t *)(uintptr_t)regs[modrm & 7];
	}

	uint32_t in[4], out[4];
	int count = scalar ? 1 : 4;
	memcpy(in, src, 4 * count);
	for (int i = 0; i < count; ++i) {
		out[i] = rsqrt ? intelRsqrt(in[i]) : intelRcp(in[i]);
	}
	memcpy(xmm + 16 * ((modrm >> 3) & 7), out, 4 * count);

	ctx->Eip += patched->site->len;
	return EXCEPTION_CONTINUE_EXECUTION;
}

// The module's base address, or 0 if it is not loaded or its code is not the build the table was made from
static uintptr_t findModule(int module) {
	auto base = (uintptr_t)GetModuleHandleA(RECIP_MODULES[module]);
	if (!base) return 0;

	for (auto &site : RECIP_SITES) {
		if (site.module != module || !memcmp((void *)(base + site.rva), site.bytes, site.len)) continue;
		console->Warning("sar_rng_fix: %s is not the known build (+0x%x): results can differ between Intel and AMD CPUs\n", RECIP_MODULES[module], site.rva);
		return 0;
	}
	return base;
}

static void writeCode(uintptr_t addr, uint8_t byte) {
	*(uint8_t *)addr = byte;
	FlushInstructionCache(GetCurrentProcess(), (void *)addr, 1);
}

static void enable() {
	uintptr_t base[NUM_MODULES];
	for (int i = 0; i < NUM_MODULES; ++i) base[i] = findModule(i);

	g_numPatched = 0;
	for (auto &site : RECIP_SITES) {
		if (base[site.module]) g_patched[g_numPatched++] = {base[site.module] + site.rva, &site};
	}
	std::sort(g_patched, g_patched + g_numPatched, [](const PatchedSite &a, const PatchedSite &b) { return a.addr < b.addr; });

	if (!g_exceptionHandler) g_exceptionHandler = AddVectoredExceptionHandler(1, onException);  // 1: before SAR's crash handler

	for (int i = 0; i < g_numPatched; ++i) {
		Memory::UnProtect((void *)g_patched[i].addr, 1);
		writeCode(g_patched[i].addr, 0xF4);  // hlt
	}
	g_enabled = true;
}

// The handler and g_patched stay: another thread may be about to run an instruction it still read as HLT
static void disable() {
	for (int i = 0; i < g_numPatched; ++i) {
		writeCode(g_patched[i].addr, g_patched[i].site->bytes[0]);
	}
	g_enabled = false;
}

void TasDeterminism::IntelRecipFrame() {
	if (Enabled() == g_enabled) return;
	if (g_enabled) {
		disable();
	} else {
		enable();
	}
}

void TasDeterminism::UnhookIntelRecip() {
	if (g_enabled) disable();
	if (g_exceptionHandler) RemoveVectoredExceptionHandler(g_exceptionHandler);
	g_exceptionHandler = nullptr;
}

#else

void TasDeterminism::IntelRecipFrame() {}
void TasDeterminism::UnhookIntelRecip() {}

#endif
