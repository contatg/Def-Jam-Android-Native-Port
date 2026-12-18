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
    int failed;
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
    h->current_n=h->paired=h->moving=h->found=0;h->failed=0;
}
static inline void fg_index_previous(FgHistory *h)
{
    memset(h->head,0,sizeof h->head);
    /* Reverse insertion preserves occurrence order for repeated geometry. */
    for(unsigned i=h->previous_n;i>0;--i){
        uint64_t key=h->previous[i-1].key;
        unsigned slot=(unsigned)(key^(key>>32))&2047u;
        h->next[i-1]=h->head[slot];h->head[slot]=(uint16_t)i;
    }
}
static inline void fg_history_record(FgHistory *h, uint64_t key, uint32_t offset, const float *values)
{
    FgEntry *e, *p;
    unsigned n=h->current_n;
    if (!h->current || n>=FG_DRAWS) { h->failed=1; return; }
    e=&h->current[h->current_n++];
    e->key=key; e->offset=offset; e->paired=e->changed=0;
    memcpy(e->constants,values,sizeof e->constants);
    /* Index the complete previous frame. A reordered draw or a missing
     * run of geometry cannot strand all later matches behind one cursor. */
    if(!h->previous_n)return;
    if(!n)fg_index_previous(h);
    uint16_t *link=&h->head[(unsigned)(key^(key>>32))&2047u];
    while(*link && h->previous[*link-1].key!=key)link=&h->next[*link-1];
    if(!*link)return;
    unsigned m=*link-1;
    *link=h->next[m];
    ++h->found;p=&h->previous[m];e->match=m;
    if(!memcmp(e->constants,p->constants,sizeof e->constants)){
        e->paired=1;++h->paired;return;
    }
    /* One bit per 64-byte block. Only changed registers need validation,
     * midpoint writes and restoration. Never read back mapped GPU memory. */
    e->changed_blocks=0;
    for(unsigned block=0;block<FG_FLOATS/16;++block){
        unsigned at=block*16;
        if(!memcmp(p->constants+at,values+at,16*sizeof(float)))continue;
        for(unsigned i=at;i<at+16;++i){
            float a=p->constants[i], b=values[i];
            if(!isfinite(a)||!isfinite(b) || fabsf(b-a)>1.0f+0.25f*fmaxf(fabsf(a),fabsf(b))) return;
        }
        e->changed_blocks|=UINT64_C(1)<<block;
    }
    e->paired=1; ++h->paired;
    e->changed=1;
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
        for(uint64_t bits=e->changed_blocks;bits;bits&=bits-1){
            unsigned at=(unsigned)__builtin_ctzll(bits)*16;
            if(blend){
                for(unsigned i=at;i<at+16;++i)dst[i]=0.5f*p[i]+0.5f*e->constants[i];
            }else memcpy(dst+at,e->constants+at,16*sizeof(float));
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
