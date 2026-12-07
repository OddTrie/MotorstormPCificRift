#ifndef PPU_VMX_FMA4_H
#define PPU_VMX_FMA4_H
/* Optional four-lane implementation; include before generated PPU headers.
 * Scalar semantics remain available as an independent differential oracle. */
#define vmx_vmaddfp vmx_vmaddfp_scalar
#define vmx_vnmsubfp vmx_vnmsubfp_scalar
#include "ppu_vmx.h"
#undef vmx_vmaddfp
#undef vmx_vnmsubfp
#if defined(__FMA__) && defined(__SSE4_1__)
#include <immintrin.h>
VMX_INL __m128i vmx_fma4_flush(__m128i x) {
 const __m128i denorm=_mm_cmpeq_epi32(_mm_and_si128(x,_mm_set1_epi32(0x7f800000)),_mm_setzero_si128());
 return _mm_andnot_si128(_mm_and_si128(denorm,_mm_set1_epi32(0x7fffffff)),x);
}
VMX_INL void vmx_fma4(void* d_,const void* a_,const void* b_,const void* c_,uint32_t vscr,int negative) {
 const __m128i swap=_mm_setr_epi8(3,2,1,0,7,6,5,4,11,10,9,8,15,14,13,12);
 __m128i a,b,c;memcpy(&a,a_,16);memcpy(&b,b_,16);memcpy(&c,c_,16);
 a=_mm_shuffle_epi8(a,swap);b=_mm_shuffle_epi8(b,swap);c=_mm_shuffle_epi8(c,swap);
 if(vscr & VMX_NJ){a=vmx_fma4_flush(a);b=vmx_fma4_flush(b);c=vmx_fma4_flush(c);}
 if(negative)b=_mm_xor_si128(b,_mm_set1_epi32((int32_t)0x80000000u));
 __m128i r=_mm_castps_si128(_mm_fmadd_ps(_mm_castsi128_ps(a),_mm_castsi128_ps(c),_mm_castsi128_ps(b)));
 if(negative)r=_mm_xor_si128(r,_mm_set1_epi32((int32_t)0x80000000u));
 const __m128i nan=_mm_cmpgt_epi32(_mm_and_si128(r,_mm_set1_epi32(0x7fffffff)),_mm_set1_epi32(0x7f800000));
 r=_mm_blendv_epi8(r,_mm_set1_epi32(0x7fc00000),nan);
 if(vscr & VMX_NJ)r=vmx_fma4_flush(r);
 r=_mm_shuffle_epi8(r,swap);memcpy(d_,&r,16);
}
VMX_INL void vmx_vmaddfp(void*d,const void*a,const void*b,const void*c,uint32_t vscr){vmx_fma4(d,a,b,c,vscr,0);}
VMX_INL void vmx_vnmsubfp(void*d,const void*a,const void*b,const void*c,uint32_t vscr){vmx_fma4(d,a,b,c,vscr,1);}
#else
VMX_INL void vmx_vmaddfp(void*d,const void*a,const void*b,const void*c,uint32_t vscr){vmx_vmaddfp_scalar(d,a,b,c,vscr);}
VMX_INL void vmx_vnmsubfp(void*d,const void*a,const void*b,const void*c,uint32_t vscr){vmx_vnmsubfp_scalar(d,a,b,c,vscr);}
#endif
#endif
