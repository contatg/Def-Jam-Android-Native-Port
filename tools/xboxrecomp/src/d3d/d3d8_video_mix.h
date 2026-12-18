/* Packed 4:2:2 movie frames. Keep history in cached host memory, never
 * read the Vulkan upload ring. BT.601 conversion is identical to row_to_argb. */
#include <stdint.h>
#include <string.h>
#define DJ_MOVIE_W 640u
#define DJ_MOVIE_H 480u
#define DJ_MOVIE_BYTES (DJ_MOVIE_W*DJ_MOVIE_H*2u)
static inline unsigned dj_clip(int v){return v<0?0u:v>255?255u:(unsigned)v;}
static inline uint32_t dj_pixel(int y,int r,int g,int b){
    int c=298*(y-16)+128;
    return 0xff000000u|dj_clip((c+r)>>8)|(dj_clip((c+g)>>8)<<8)|(dj_clip((c+b)>>8)<<16);
}
static inline void dj_video_row(const uint8_t *a,const uint8_t *b,uint32_t *dst,unsigned w,unsigned y){
    for(unsigned x=0;x<w;x+=2,a+=4){
        uint32_t src;memcpy(&src,a,4);
        if(b){
            uint32_t other;memcpy(&other,b,4);b+=4;
            src=(src&other)+(((src^other)&0xfefefefeu)>>1);
        }
        uint8_t q[4];memcpy(q,&src,4);
        int u=q[1-y]-128,v=q[3-y]-128;
        int r=409*v,g=-100*u-208*v,bl=516*u;
        dst[x]=dj_pixel(q[y],r,g,bl);dst[x+1]=dj_pixel(q[2+y],r,g,bl);
    }
}
static inline int dj_same_shot(const uint8_t *a,const uint8_t *b,unsigned y){
    unsigned sad=0,n=0;
    for(unsigned row=8;row<DJ_MOVIE_H;row+=16)
        for(unsigned col=8;col<DJ_MOVIE_W;col+=16){
            unsigned i=(row*DJ_MOVIE_W+col)*2+y;
            int d=(int)a[i]-b[i];sad+=(unsigned)(d<0?-d:d);++n;
        }
    return sad>0 && sad<42*n;
}

/* Weighted RGB interpolation using packed 8-bit lanes. Use host-cached
 * frames, never read the write-combined upload ring. */
static inline uint32_t dj_half13(uint32_t a,uint32_t b){
    return (a&b)+(((a^b)&0xfefefefeu)>>1);
}
static inline void dj_mix13(const uint32_t *a,const uint32_t *b,uint32_t *dst,unsigned n,unsigned quarter){
    if(quarter==2){
        for(unsigned i=0;i<n;i++)dst[i]=dj_half13(a[i],b[i]);
    }else{
        const uint32_t *nearFrame=quarter==1?a:b;
        for(unsigned i=0;i<n;i++)dst[i]=dj_half13(nearFrame[i],dj_half13(a[i],b[i]));
    }
}
static inline int dj_shot13(const uint32_t *a,const uint32_t *b){
    unsigned sum=0,count=0;
    for(unsigned y=8;y<DJ_MOVIE_H;y+=16)for(unsigned x=8;x<DJ_MOVIE_W;x+=16){
        unsigned i=y*DJ_MOVIE_W+x;
        for(unsigned k=0;k<24;k+=8){
            int d=(int)((a[i]>>k)&255)-(int)((b[i]>>k)&255);
            sum+=(unsigned)(d<0?-d:d);++count;
        }
    }
    return sum>0 && sum<42*count;
}
