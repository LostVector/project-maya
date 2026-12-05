// E4M3 rounded values fit exactly in binary16. Keep the activation
// scale outside the matrix product, just as the native FP8 path does.
__device__ __forceinline__ _Float16 fp8_via_half(float value) {
    const float magnitude = fabsf(value);
    if (magnitude < 0.015625f)
        return (_Float16) copysignf(rintf(magnitude * 512.0f) * (1.0f / 512.0f), value);
    const uint16_t bits = __half_as_ushort(__float2half_rn(fminf(magnitude, 448.0f)));
    const uint16_t rounded = (bits + 63u + ((bits >> 7) & 1u)) & ~127u;
    return (_Float16) __half2float(__ushort_as_half(rounded | (__float_as_uint(value) >> 16 & 0x8000u)));
}
template <bool GATE_UP>
__global__ void __launch_bounds__(64) mx_set_fp8_compact_kernel(const SetK a) {
#if defined(__gfx1151__)
    pdl_wait();
    pdl_trigger();
    constexpr int rows=16, columns=32;
    struct Tiles {
        _Float16 x[rows][32], g[columns][32], u[GATE_UP ? columns : 1][32];
        float xs[rows], gs[columns], us[GATE_UP ? columns : 1];
    };
    __shared__ Tiles t;
    const int tid=threadIdx.x, tr=tid>>2, tq=tid&3;
    const int e=blockIdx.z, lo=a.bounds[e]-a.row0, end=a.bounds[e+1]-a.row0;
    const int r0=lo+blockIdx.x*rows, c0=blockIdx.y*columns;
    if (r0>=end || end-lo<=a.skip_le) return;
    const int nr=min(rows,end-r0);
    const int sr=tr<nr ? (GATE_UP ? a.idx[r0+tr] : r0+tr) : -1;
    const int k=GATE_UP ? a.n_embd : a.n_ff;
    const size_t rb=mx_row_bytes(k);
    const uint8_t* blob=a.resident_groups ? reinterpret_cast<const uint8_t*>(a.resident_groups[e]) : a.wbase+(size_t)e*a.stride;
    const int lane=tid&31, l16=lane&15, hi=lane>>4, output_column=(tid>>5)*16+l16;
    f8v gate{}, up{};
    for (int kb=0;kb<k/kMxBlock;++kb) {
#pragma unroll
        for (int m=0;m<(GATE_UP?2:1);++m) {
#pragma unroll
            for (int out=tr;out<columns;out+=rows) {
                const uint8_t* q=blob+a.tr[GATE_UP?m:2]+(size_t)(c0+out)*rb+(size_t)kb*kMxBytes;
#pragma unroll
                for (int j=0;j<8;++j) {
                    const uint32_t b=q[1+(tq&1)*8+j];
                    const uint32_t nibble=(tq&2)?(b>>4):(b&15u);
                    constexpr float mag[]={0,1,2,3,4,6,8,12};
                    const float val=mag[nibble&7u];
                    (m==0?t.g:t.u)[out][tq*8+j]=(_Float16)((nibble&8u)?-val:val);
                }
                if (tq==0) (m==0?t.gs:t.us)[out]=e8m0_half(q[0]);
            }
        }
        float values[8];
        float peak=0.0f;
#pragma unroll
        for (int j=0;j<8;++j) {
            const size_t at=(size_t)max(sr,0)*a.ldx+(size_t)kb*32+tq*8+j;
            const uint16_t bits=sr<0?0:GATE_UP?bf16_rn(a.xf[at]):reinterpret_cast<const uint16_t*>(a.xh)[at];
            values[j]=__uint_as_float((uint32_t)bits<<16);
            peak=fmaxf(peak,fabsf(values[j]));
        }
        peak=fmaxf(peak,__shfl_xor(peak,1));
        peak=fmaxf(peak,__shfl_xor(peak,2));
        const uint32_t bits=__float_as_uint(fmaxf(peak,1e-4f)*(1.0f/448.0f));
        const uint32_t exponent=(bits>>23)+((bits&0x7fffffu)!=0);
        const float inv=__uint_as_float((254u-exponent)<<23);
        if (tq==0) t.xs[tr]=__uint_as_float(exponent<<23);
#pragma unroll
        for (int j=0;j<8;++j) t.x[tr][tq*8+j]=fp8_via_half(values[j]*inv);
        __syncthreads();
        f8v g{}, u{};
#pragma unroll
        for (int offset=0;offset<32;offset+=16) {
            h16v av, bv;
#pragma unroll
            for (int i=0;i<16;++i) {
                av[i]=t.x[l16][offset+i];
                bv[i]=t.g[output_column][offset+i];
            }
            g=set_wmma(av,bv,g);
            if (GATE_UP) {
#pragma unroll
                for (int i=0;i<16;++i) bv[i]=t.u[output_column][offset+i];
                u=set_wmma(av,bv,u);
            }
        }
#pragma unroll
        for (int i=0;i<8;++i) {
            const float scale=t.xs[set_wmma_row(i,hi)];
            gate[i]=fmaf(g[i],scale*t.gs[output_column],gate[i]);
            if (GATE_UP) up[i]=fmaf(u[i],scale*t.us[output_column],up[i]);
        }
        __syncthreads();
    }
#pragma unroll
    for (int i=0;i<8;++i) {
        const int r=set_wmma_row(i,hi);
        if (r>=nr) continue;
        const size_t out=(size_t)(r0+r)*a.ldo+c0+output_column;
        if (GATE_UP) reinterpret_cast<uint16_t*>(a.h)[out]=bf16_rn(swiglu(gate[i],up[i],a.limit));
        else a.y[out]=gate[i];
    }
#else
    // The worker validates gfx1151 before it can dispatch this kernel.
    (void) a;
#endif
}
