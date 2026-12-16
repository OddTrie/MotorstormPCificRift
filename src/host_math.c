/* host_math.c -- the exe's own fma / fmaf (hardware FMA).
 *
 * Why: lifted PPU chunks outside PORT_PPU_FMA_CHUNKS (built without -mfma)
 * turn fma()/fmaf() into library calls. Under Wine/Proton (Steam Deck) those
 * resolve to Wine's ucrtbase, a software fused multiply-add: a Deck race
 * profile (2026-12-11, pb1) had fmaf alone at 0.7% of the main PPU thread
 * (vmx_vmaddfp in non-FMA chunks). A definition in an object file of the exe
 * wins over the CRT import library, so those calls land here. The result is
 * the same correctly rounded IEEE fused multiply-add either way.
 *
 * Only built with PORT_PPU_FMA (the exe then checks AVX/FMA before guest code
 * runs); compiled with -mfma, no LTO, no builtins (CMake). */

#define HM_NB __attribute__((no_builtin))

HM_NB float fmaf(float a, float b, float c)
{
    float r;
    __asm__("vfmadd213ss %3, %2, %0" : "=x"(r) : "0"(a), "x"(b), "x"(c));
    return r;
}

HM_NB double fma(double a, double b, double c)
{
    double r;
    __asm__("vfmadd213sd %3, %2, %0" : "=x"(r) : "0"(a), "x"(b), "x"(c));
    return r;
}
