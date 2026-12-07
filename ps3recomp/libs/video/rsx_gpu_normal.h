#ifndef RSX_GPU_NORMAL_H
#define RSX_GPU_NORMAL_H
#include <string.h>
#include <stddef.h>
#include <stdint.h>
#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#endif
static inline void rsx_gpu_normal_pack(uint32_t word,float* out)
{
#if defined(__SSE2__) || defined(_M_X64)
    const __m128i halves=_mm_unpacklo_epi16(_mm_cvtsi32_si128((int32_t)word),_mm_setzero_si128());
    _mm_storeu_ps(out,_mm_cvtepi32_ps(halves));
#else
    out[0]=(float)(word & 65535u);out[1]=(float)(word>>16);out[2]=out[3]=0.0f;
#endif
}
/* Transport as two exactly representable 16-bit integers in finite floats.
 * This avoids relying on NaN payload or denormal preservation in vertex input. */
static inline int rsx_gpu_normal_hlsl(char* text, size_t capacity)
{
    /* Insert before the line declaring r[] (it may start with "precise"). */
    char* at=strstr(text,"float4 r[32];");
    while(at && at>text && at[-1]!='\n') at--;
    static const char code[]=
        "    uint _normal_mask=(uint)vp_posoffset.w;\n"
        "    [unroll] for(int _normal_i=0;_normal_i<16;_normal_i++) {\n"
        "      if((_normal_mask & (1u << _normal_i)) != 0) {\n"
        "        uint _normal_w=(uint)v[_normal_i].x | ((uint)v[_normal_i].y << 16);\n"
        "        int _normal_x=((int)(_normal_w << 21)) >> 21;\n"
        "        int _normal_y=((int)(_normal_w << 10)) >> 21;\n"
        "        int _normal_z=((int)_normal_w) >> 22;\n"
        "        v[_normal_i]=float4((float)_normal_x/1023.0,(float)_normal_y/1023.0,(float)_normal_z/511.0,1.0);\n"
        "      }\n    }\n";
    const size_t n=strlen(text), add=sizeof(code)-1;
    if(!at || n>=capacity || add>capacity-n-1) return 0;
    memmove(at+add,at,strlen(at)+1);memcpy(at,code,add);return 1;
}
#endif
