#ifndef DEFJAM_D3D8_FRAMEGEN_H
#define DEFJAM_D3D8_FRAMEGEN_H
/* Independent Xbox/Vulkan prototype inspired by TK3's matrix interpolation.
 * No TK3 implementation is copied. Ordinal + geometry/state signatures are
 * conservative: an unmatched draw stays current; a mostly unmatched frame
 * is never replayed. Native simulation and CPU-transformed HUD are untouched. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#define FG_FLOATS (192u * 4u)
#define FG_DRAWS 1024u

typedef struct {
    uint64_t key;
    uint32_t offset;
    int paired, changed;
    unsigned match;
    uint64_t changed_blocks;
    float constants[FG_FLOATS];
} FgEntry;
typedef struct {
    FgEntry *previous, *current;
    unsigned previous_n, current_n, paired, moving, found;
    uint16_t head[2048], next[FG_DRAWS];
    int failed, indexed;
} FgHistory;
static inline uint64_t fg_hash(const void *ptr, size_t n, uint64_t hash)
{
    const unsigned char *p = (const unsigned char *)ptr;
    while(n--) { hash ^= *p++; hash *= 1099511628211ull; }
    return hash;
}
static inline int fg_history_alloc(FgHistory *h)
{
    if (h->previous && h->current) return 1;
    h->previous = (FgEntry *)calloc(FG_DRAWS, sizeof(FgEntry));
    h->current = (FgEntry *)calloc(FG_DRAWS, sizeof(FgEntry));
    if (!h->previous || !h->current) {
        free(h->previous); free(h->current); h->previous=h->current=NULL; return 0;
    }
    return 1;
}
static inline void fg_history_begin(FgHistory *h)
{
    h->current_n=h->paired=h->moving=h->found=0;h->failed=h->indexed=0;
}
static inline void fg_index_previous(FgHistory *h,unsigned first)
{
    h->indexed=1;
    memset(h->head,0,sizeof h->head);
    /* Reverse insertion preserves occurrence order for repeated geometry. */
    for(unsigned i=h->previous_n;i>first;--i){
        uint64_t key=h->previous[i-1].key;
        unsigned slot=(unsigned)(key^(key>>32))&2047u;
        h->next[i-1]=h->head[slot];h->head[slot]=(uint16_t)i;
    }
}
/* Validate four lanes together on ARM64. Use bit tests for non-finite
 * inputs so fast-math cannot silently accept a NaN transform. */
static inline int fg_safe16(const float *a,const float *b)
{
#if defined(__GNUC__) || defined(__clang__)
    typedef float F4 __attribute__((vector_size(16)));
    typedef uint32_t U4 __attribute__((vector_size(16)));
    U4 bad={0,0,0,0};
    for(unsigned i=0;i<16;i+=4){
        U4 ua,ub,ud;
        F4 va,vb,delta,maximum;
        memcpy(&ua,a+i,16);memcpy(&ub,b+i,16);
        memcpy(&va,&ua,16);memcpy(&vb,&ub,16);
        ua &= 0x7fffffffu;ub &= 0x7fffffffu;
        U4 choose=(U4)(ua>ub);
        U4 largest=(choose&ua)|(~choose&ub);
        bad |= (U4)(largest>=0x7f800000u);
        memcpy(&maximum,&largest,16);
        delta=vb-va;memcpy(&ud,&delta,16);ud &= 0x7fffffffu;memcpy(&delta,&ud,16);
        bad |= (U4)(delta>1.0f+0.25f*maximum);
    }
    return !(bad[0]|bad[1]|bad[2]|bad[3]);
#else
    for(unsigned i=0;i<16;i++)
        if(!isfinite(a[i])||!isfinite(b[i])||fabsf(b[i]-a[i])>1.0f+0.25f*fmaxf(fabsf(a[i]),fabsf(b[i])))return 0;
    return 1;
#endif
}
static inline void fg_history_record(FgHistory *h, uint64_t key, uint32_t offset, const float *values)
{
    FgEntry *e, *p;
    unsigned n=h->current_n;
    if (!h->current || n>=FG_DRAWS) { h->failed=1; return; }
    e=&h->current[h->current_n++];
    e->key=key; e->offset=offset; e->paired=e->changed=0;
    memcpy(e->constants,values,sizeof e->constants);
    /* Consume an identical prefix directly. Index only the unmatched suffix
     * at the first reorder, retaining FIFO pairing for duplicate keys. */
    if(!h->previous_n)return;
    unsigned m=n;
    if(h->indexed || n>=h->previous_n || h->previous[n].key!=key){
        if(!h->indexed){
            if(n>=h->previous_n)return;
            fg_index_previous(h,n);
        }
        uint16_t *link=&h->head[(unsigned)(key^(key>>32))&2047u];
        while(*link && h->previous[*link-1].key!=key)link=&h->next[*link-1];
        if(!*link)return;
        m=*link-1;
        *link=h->next[m];
    }
    ++h->found;p=&h->previous[m];e->match=m;
    /* Skip unchanged runs once instead of scanning the whole palette twice. */
    /* One bit per 64-byte block. Only changed registers need validation,
     * midpoint writes and restoration. Never read back mapped GPU memory. */
    e->changed_blocks=0;
    for(unsigned block=0;block<FG_FLOATS/16;++block){
        unsigned at=block*16;
        if(!(block&3u) && !memcmp(p->constants+at,values+at,64*sizeof(float))){block+=3;continue;}
        if(!memcmp(p->constants+at,values+at,16*sizeof(float)))continue;
        if(!fg_safe16(p->constants+at,values+at))return;
        e->changed_blocks|=UINT64_C(1)<<block;
    }
    e->paired=1; ++h->paired;
    e->changed=e->changed_blocks!=0;
    h->moving+=e->changed;
}
static inline int fg_history_ready(const FgHistory *h)
{ return !h->failed && h->current_n && h->moving && h->found*4>=h->current_n*3 && h->paired*3>=h->current_n; }
static inline void fg_history_write(const FgHistory *h, unsigned char *ubo, size_t size, int blend)
{
    for(unsigned n=0;n<h->current_n;++n) {
        const FgEntry *e=&h->current[n];
        float *dst;
        if(!e->paired || !e->changed)continue;
        if(e->offset>size || sizeof e->constants>size-e->offset) continue;
        dst=(float *)(ubo+e->offset);
        const float *p=h->previous[e->match].constants;
        /* Adjacent changed matrices share one vectorizable loop. At most
         * 48 bits are live, so the complement always has a set bit. */
        for(uint64_t bits=e->changed_blocks;bits;){
            unsigned first=(unsigned)__builtin_ctzll(bits);
            unsigned run=(unsigned)__builtin_ctzll(~(bits>>first));
            unsigned at=first*16, end=at+run*16;
            bits&=UINT64_MAX<<(first+run);
            if(blend){
                for(unsigned i=at;i<end;++i)dst[i]=0.5f*p[i]+0.5f*e->constants[i];
            }else memcpy(dst+at,e->constants+at,(end-at)*sizeof(float));
        }
    }
}
static inline void fg_history_finish(FgHistory *h, int valid)
{
    FgEntry *swap=h->previous;h->previous=h->current;h->current=swap;
    h->previous_n=valid&&!h->failed?h->current_n:0;
    fg_history_begin(h);
}
static inline void fg_history_free(FgHistory *h)
{ free(h->previous);free(h->current);memset(h,0,sizeof *h); }
#endif
