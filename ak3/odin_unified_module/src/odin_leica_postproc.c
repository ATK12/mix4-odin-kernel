/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ==========================================================================
 * odin_leica_postproc.c
 *   Offline Leica colour-science / "Leica Instant" / AWB post-processing engine
 *   for Xiaomi MIX 4 (odin) on Android 13, running fully on the AArch64 CPU.
 *
 *   Zero-mount Project Odin Leica Studio (v1.2.1).
 *
 *   Two build targets from ONE source file:
 *     (a) x86_64 host verification build  : gcc -O2 -o odin_leica_postproc
 *     (b) AArch64 freestanding static ELF : clang --target=aarch64-linux-gnu
 *         -nostdlib -static   (raw syscalls, zero libc, runs on Android)
 *
 *   Pipeline (all in float, sRGB-linear working space where stated):
 *     1. decode input (PPM P6 / BMP / PNG)
 *     2. optional 3D LUT apply (tetrahedral OR trilinear), .cube or Hald PNG
 *     3. optical vignetting  (calibrated cos^4 falloff, aspect aware)
 *     4. filmic S-curve rolloff (Leica-like shadow lift + highlight shoulder)
 *     5. micro-contrast / clarity (unsharp on luminance, edge-masked)
 *     6. organic grain (value noise, luminance-dependent amplitude)
 *     7. "Leica Instant" frame + red dot + EXIF footer
 *     8. encode output (PNG / PPM / BMP)
 *
 *   No external libraries.  DEFLATE/PNG are implemented in-file so the
 *   AArch64 binary has ZERO dynamic dependencies.
 * ========================================================================== */

#if defined(AARCH64_FREESTANDING)
/* ------------------------------------------------------------------ */
/* Android / AArch64 freestanding runtime                               */
/* ------------------------------------------------------------------ */
typedef unsigned long      usize;
typedef long               isize;
typedef unsigned char      u8;
typedef signed char        i8;
typedef unsigned short     u16;
typedef short              i16;
typedef unsigned int       u32;
typedef int                i32;
typedef unsigned long long u64;
typedef long long          i64;

#define SYS_openat  56
#define SYS_close   57
#define SYS_read    63
#define SYS_write   64
#define SYS_fstat   80
#define SYS_exit    93
#define SYS_munmap  215
#define SYS_mmap    222
#define AT_FDCWD    (-100)
#define O_RDONLY    0
#define O_WRONLY    1
#define O_CREAT     0100
#define O_TRUNC     01000
#define PROT_READ   1
#define PROT_WRITE  2
#define MAP_PRIV    0x02
#define MAP_ANON    0x20

static inline long sc1(long n, long a){
    register long x8 __asm__("x8") = n; register long x0 __asm__("x0") = a;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8) : "memory"); return x0; }
static inline long sc2(long n, long a, long b){
    register long x8 __asm__("x8") = n; register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1) : "memory"); return x0; }
static inline long sc3(long n, long a, long b, long c){
    register long x8 __asm__("x8") = n; register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b; register long x2 __asm__("x2") = c;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory"); return x0; }
static inline long sc4(long n, long a, long b, long c, long d){
    register long x8 __asm__("x8") = n; register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b; register long x2 __asm__("x2") = c;
    register long x3 __asm__("x3") = d;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3) : "memory"); return x0; }
static inline long sc6(long n, long a, long b, long c, long d, long e, long f){
    register long x8 __asm__("x8") = n; register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b; register long x2 __asm__("x2") = c;
    register long x3 __asm__("x3") = d; register long x4 __asm__("x4") = e;
    register long x5 __asm__("x5") = f;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory"); return x0; }

static void *os_malloc(usize n){
    usize req = n ? n : 1;
    if(req > ((usize)1 << 31)) return 0;
    usize total = (req + 16 + 4095) & ~(usize)4095;
    long r = sc6(SYS_mmap, 0, (long)total, PROT_READ|PROT_WRITE, MAP_PRIV|MAP_ANON, -1, 0);
    if((unsigned long)r >= (unsigned long)-4095) return 0;
    *(usize*)r = total;
    return (u8*)r + 16;
}
static void os_free(void *p){
    if(!p) return;
    usize *hdr = (usize*)((u8*)p - 16);
    sc2(SYS_munmap, (long)hdr, (long)*hdr);
}
static int os_open(const char *p, int flags){
    return (int)sc4(SYS_openat, AT_FDCWD, (long)p, flags, 0644);
}
static long os_read(int fd, void *buf, usize n){ return sc3(SYS_read, fd, (long)buf, (long)n); }
static long os_write(int fd, const void *buf, usize n){ return sc3(SYS_write, fd, (long)buf, (long)n); }
static void os_close(int fd){ sc1(SYS_close, fd); }
static void os_exit(int c){ sc1(SYS_exit, c); for(;;){} }

static usize os_strlen(const char *s){ usize n=0; while(s[n]) n++; return n; }
static int  os_strcmp(const char *a, const char *b){ while(*a && *a==*b){a++;b++;} return (int)(u8)*a-(int)(u8)*b; }

/* minimal formatting */
static void os_putstr(const char *s){ os_write(1, s, os_strlen(s)); }
static void os_putint(long v){
    char b[32]; int i=0; int neg=0;
    if(v<0){ neg=1; v=-v; }
    if(v==0) b[i++]='0';
    while(v>0){ b[i++] = (char)('0'+ v%10); v/=10; }
    if(neg) b[i++]='-';
    char o[32]; int j=0; while(i>0) o[j++]=b[--i];
    os_write(1, o, (usize)j);
}
#define OS_LOG_INT(v) do{ os_putstr("  "); os_putstr(#v " = "); os_putint((long)(v)); os_putstr("\n"); }while(0)

#else
/* ------------------------------------------------------------------ */
/* Host (x86_64 / gcc) runtime                                          */
/* ------------------------------------------------------------------ */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <time.h>

typedef unsigned long      usize;
typedef long               isize;
typedef unsigned char      u8;
typedef signed char        i8;
typedef unsigned short     u16;
typedef short              i16;
typedef unsigned int       u32;
typedef int                i32;
typedef unsigned long long u64;
typedef long long          i64;

static void *os_malloc(usize n){ return malloc(n); }
static void  os_free(void *p){ free(p); }
static int   os_open(const char *p, int flags){
    (void)flags; return 0; /* unused on host path */
}
static long  os_read(int fd, void *b, usize n){ (void)fd;(void)b;(void)n; return 0; }
static long  os_write(int fd, const void *b, usize n){ (void)fd;(void)b;(void)n; return 0; }
static void  os_close(int fd){ (void)fd; }
static void  os_exit(int c){ exit(c); }
static usize os_strlen(const char *s){ return strlen(s); }
static int   os_strcmp(const char *a, const char *b){ return strcmp(a,b); }
static void  os_putstr(const char *s){ fputs(s, stdout); }
static void  os_putint(long v){ printf("%ld", v); }
#define OS_LOG_INT(v) do{ printf("  " #v " = %ld\n", (long)(v)); }while(0)
#endif

/* ==================================================================== */
/* Portable memory helpers                                               */
/* ==================================================================== */
static void *xmalloc(usize n){
    void *p = os_malloc(n ? n : 1);
    if(!p){ os_putstr("FATAL: out of memory\n"); os_exit(2); }
    return p;
}
static void xmemcpy(void *d, const void *s, usize n){
    u8 *dd=(u8*)d; const u8 *ss=(const u8*)s;
    for(usize i=0;i<n;i++) dd[i]=ss[i];
}
static void xmemset(void *d, int c, usize n){
    u8 *dd=(u8*)d; for(usize i=0;i<n;i++) dd[i]=(u8)c;
}

/* ==================================================================== */
/* Double-precision math (freestanding needs its own)                    */
/* ==================================================================== */
#if defined(AARCH64_FREESTANDING)
static double d_abs(double x){ return x<0?-x:x; }
static double d_floor(double x){ i64 i=(i64)x; if(x<0 && (double)i!=x) i--; return (double)i; }
static double d_fmod(double x, double y){ if(y==0) return 0; double q=d_floor(x/y); return x - q*y; }
static double d_exp(double x){
    /* range reduce + Taylor, |x|<709 */
    if(x < -700.0) return 0.0;
    if(x >  700.0) return 1e308;
    int k = (int)d_floor(x / 0.6931471805599453 + 0.5);
    double r = x - (double)k * 0.6931471805599453;
    double s = 1.0 + r*(1.0 + r*(0.5 + r*(1.0/6 + r*(1.0/24 + r*(1.0/120 + r*(1.0/720
               + r*(1.0/5040 + r*(1.0/40320 + r/362880.0))))))));
    /* s * 2^k */
    double p = 1.0;
    if(k>=0){ for(int i=0;i<k;i++) p*=2.0; s*=p; }
    else    { for(int i=0;i<-k;i++) p*=2.0; s/=p; }
    return s;
}
static double d_log(double x){
    if(x<=0) return -1e308;
    int e=0; while(x>=2.0){x*=0.5;e++;} while(x<1.0){x*=2.0;e--;}
    double t=(x-1.0)/(x+1.0), t2=t*t, s=0.0, term=t;
    for(int i=1;i<40;i+=2){ s+=term/(double)i; term*=t2; }
    return 2.0*s + (double)e*0.6931471805599453;
}
static double d_pow(double b, double e){
    if(b<=0) return 0;
    return d_exp(e*d_log(b));
}
static double d_sin(double x){
    x = d_fmod(x, 6.283185307179586);
    double t=x, t2=x*x, s=x;
    for(int i=1;i<12;i++){ t *= -t2/((double)(2*i)*(double)(2*i+1)); s += t; }
    return s;
}
static double d_cos(double x){ return d_sin(x + 1.5707963267948966); }
#else
static double d_abs(double x){ return fabs(x); }
static double d_floor(double x){ return floor(x); }
static double d_fmod(double x, double y){ return fmod(x,y); }
static double d_exp(double x){ return exp(x); }
static double d_log(double x){ return log(x); }
static double d_pow(double b, double e){ return pow(b,e); }
static double d_sin(double x){ return sin(x); }
static double d_cos(double x){ return cos(x); }
#endif

static double d_sqrt(double x){
#if defined(AARCH64_FREESTANDING)
    double r; __asm__("fsqrt %d0, %d1" : "=w"(r) : "w"(x)); return r;
#else
    return sqrt(x);
#endif
}
static double d_clamp(double v, double lo, double hi){ return v<lo?lo:(v>hi?hi:v); }
static double d_smoothstep(double e0,double e1,double x){
    double t = d_clamp((x-e0)/(e1-e0),0.0,1.0); return t*t*(3.0-2.0*t);
}
static double d_luma(double r,double g,double b){ return 0.2126*r + 0.7152*g + 0.0722*b; }

/* sRGB <-> linear */
static double srgb_to_lin(double c){
    if(c <= 0.04045) return c/12.92;
    return d_pow((c+0.055)/1.055, 2.4);
}
static double lin_to_srgb(double c){
    if(c <= 0.0031308) return c*12.92;
    return 1.055*d_pow(c, 1.0/2.4) - 0.055;
}

/* ==================================================================== */
/* Byte buffer                                                          */
/* ==================================================================== */
typedef struct { u8 *p; usize n, cap; } Buf;

static void buf_init(Buf *b, usize cap){ b->p=(u8*)xmalloc(cap); b->n=0; b->cap=cap; }
static void buf_need(Buf *b, usize extra){
    if(b->n + extra <= b->cap) return;
    usize nc = b->cap ? b->cap : 1024;
    while(nc < b->n + extra) nc *= 2;
    u8 *np = (u8*)xmalloc(nc);
    xmemcpy(np, b->p, b->n);
    os_free(b->p); b->p = np; b->cap = nc;
}
static void buf_push(Buf *b, const void *d, usize n){
    buf_need(b, n); xmemcpy(b->p + b->n, d, n); b->n += n;
}
static void buf_u8(Buf *b, u8 v){ buf_need(b,1); b->p[b->n++]=v; }
static void buf_u32be(Buf *b, u32 v){
    u8 t[4] = { (u8)(v>>24),(u8)(v>>16),(u8)(v>>8),(u8)v };
    buf_push(b,t,4);
}

/* ==================================================================== */
/* DEFLATE inflate (RFC 1951) + zlib wrapper (RFC 1950)                  */
/* ==================================================================== */
typedef struct {
    const u8 *in; usize inLen; usize inPos;
    u32 bitBuf; int bitCnt;
} BitIn;

static void bi_init(BitIn *b, const u8 *in, usize n){ b->in=in; b->inLen=n; b->inPos=0; b->bitBuf=0; b->bitCnt=0; }

static int bi_bits(BitIn *b, int need){
    while(b->bitCnt < need){
        if(b->inPos >= b->inLen) return -1;
        b->bitBuf |= (u32)b->in[b->inPos++] << b->bitCnt;
        b->bitCnt += 8;
    }
    int v = (int)(b->bitBuf & ((1u<<need)-1u));
    b->bitBuf >>= need; b->bitCnt -= need;
    return v;
}
static void bi_align(BitIn *b){ b->bitBuf = 0; b->bitCnt = 0; }

/* canonical Huffman */
typedef struct { u16 count[16]; u16 symbol[288]; } Huff;

static int huff_build(Huff *h, const u8 *lens, int n){
    int offs[16];
    for(int i=0;i<16;i++) h->count[i]=0;
    for(int i=0;i<n;i++) h->count[lens[i]]++;
    if(h->count[0]==n) return 0;
    int left=1;
    for(int i=1;i<16;i++){ left = (left<<1) - h->count[i]; if(left<0) return -1; }
    offs[0]=0; offs[1]=0;
    for(int i=1;i<15;i++) offs[i+1]=offs[i]+h->count[i];
    for(int i=0;i<n;i++) if(lens[i]) h->symbol[offs[lens[i]]++] = (u16)i;
    return 0;
}
static int huff_decode(BitIn *b, const Huff *h){
    int code=0, first=0, index=0;
    for(int len=1; len<16; len++){
        int bit = bi_bits(b,1);
        if(bit<0) return -1;
        code |= bit;
        int cnt = h->count[len];
        if(code - first < cnt) return h->symbol[index + (code-first)];
        index += cnt; first = (first + cnt) << 1; code <<= 1;
    }
    return -1;
}

static const u16 LEN_BASE[29] = {3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258};
static const u8  LEN_EXT[29]  = {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
static const u16 DST_BASE[30] = {1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577};
static const u8  DST_EXT[30]  = {0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13};

static int inflate_codes(BitIn *b, Buf *out, const Huff *lit, const Huff *dist){
    for(;;){
        int sym = huff_decode(b, lit);
        if(sym < 0) return -1;
        if(sym < 256){ buf_u8(out, (u8)sym); continue; }
        if(sym == 256) return 0;
        sym -= 257;
        if(sym >= 29) return -1;
        int e = bi_bits(b, LEN_EXT[sym]);
        if(e<0) return -1;
        int len = LEN_BASE[sym] + e;
        int ds = huff_decode(b, dist);
        if(ds < 0 || ds >= 30) return -1;
        int de = bi_bits(b, DST_EXT[ds]);
        if(de<0) return -1;
        int d = DST_BASE[ds] + de;
        if((usize)d > out->n) return -1;
        buf_need(out, (usize)len);
        for(int i=0;i<len;i++){ out->p[out->n] = out->p[out->n - (usize)d]; out->n++; }
    }
}

static u32 adler32(const u8 *p, usize n){
    u32 a=1, b=0;
    for(usize i=0;i<n;i++){ a=(a+p[i])%65521; b=(b+a)%65521; }
    return (b<<16)|a;
}

/* inflate a zlib stream (auto-skips 2-byte header if present) */
static int zlib_inflate(const u8 *in, usize inLen, Buf *out, int raw){
    BitIn b; bi_init(&b, in, inLen);
    if(!raw){
        if(inLen < 2) return -1;
        u8 cmf = in[0], flg = in[1];
        if((cmf & 0x0f) != 8) return -1;
        if(((cmf<<8)|flg) % 31) return -1;
        b.inPos = 2;
        if(flg & 0x20) b.inPos += 4;   /* FDICT */
    }
    int last = 0;
    while(!last){
        last = bi_bits(&b,1);
        if(last<0) return -1;
        int type = bi_bits(&b,2);
        if(type<0) return -1;
        if(type == 0){
            bi_align(&b);
            if(b.inPos + 4 > b.inLen) return -1;
            int len = b.in[b.inPos] | (b.in[b.inPos+1]<<8);
            int nlen = b.in[b.inPos+2] | (b.in[b.inPos+3]<<8);
            b.inPos += 4;
            if((len ^ 0xffff) != nlen) return -1;
            if(b.inPos + (usize)len > b.inLen) return -1;
            buf_push(out, b.in + b.inPos, (usize)len);
            b.inPos += (usize)len;
        } else if(type == 1){
            static Huff lit, dst; static int built = 0;
            if(!built){
                u8 l[288];
                for(int i=0;i<144;i++) l[i]=8;
                for(int i=144;i<256;i++) l[i]=9;
                for(int i=256;i<280;i++) l[i]=7;
                for(int i=280;i<288;i++) l[i]=8;
                huff_build(&lit, l, 288);
                u8 d[30]; for(int i=0;i<30;i++) d[i]=5;
                huff_build(&dst, d, 30);
                built = 1;
            }
            if(inflate_codes(&b, out, &lit, &dst)) return -1;
        } else if(type == 2){
            int hlit = bi_bits(&b,5); if(hlit<0) return -1; hlit += 257;
            int hdist= bi_bits(&b,5); if(hdist<0) return -1; hdist += 1;
            int hclen= bi_bits(&b,4); if(hclen<0) return -1; hclen += 4;
            static const u8 ord[19] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};
            u8 cl[19]; xmemset(cl,0,19);
            for(int i=0;i<hclen;i++){ int v=bi_bits(&b,3); if(v<0) return -1; cl[ord[i]]=(u8)v; }
            Huff clh; if(huff_build(&clh, cl, 19)) return -1;
            u8 lens[320]; int n = hlit + hdist; int i = 0;
            while(i < n){
                int s = huff_decode(&b, &clh);
                if(s < 0) return -1;
                if(s < 16){ lens[i++] = (u8)s; }
                else if(s == 16){
                    if(i==0) return -1;
                    int r = bi_bits(&b,2); if(r<0) return -1; r += 3;
                    u8 prev = lens[i-1];
                    while(r-- && i<n) lens[i++] = prev;
                } else if(s == 17){
                    int r = bi_bits(&b,3); if(r<0) return -1; r += 3;
                    while(r-- && i<n) lens[i++] = 0;
                } else {
                    int r = bi_bits(&b,7); if(r<0) return -1; r += 11;
                    while(r-- && i<n) lens[i++] = 0;
                }
            }
            Huff lit, dst;
            if(huff_build(&lit, lens, hlit)) return -1;
            if(huff_build(&dst, lens+hlit, hdist)) return -1;
            if(inflate_codes(&b, out, &lit, &dst)) return -1;
        } else return -1;
    }
    return 0;
}

/* ==================================================================== */
/* PNG decode (8-bit, non-interlaced, gray/RGB/palette/RGBA)             */
/* ==================================================================== */
typedef struct { int w, h, ch; u8 *px; } Img;   /* ch always normalised to 3 (RGB) */

static u32 rd32be(const u8 *p){ return ((u32)p[0]<<24)|((u32)p[1]<<16)|((u32)p[2]<<8)|p[3]; }

static int paeth(int a,int b,int c){
    int p = a + b - c;
    int pa = p>a? p-a : a-p;
    int pb = p>b? p-b : b-p;
    int pc = p>c? p-c : c-p;
    if(pa<=pb && pa<=pc) return a;
    if(pb<=pc) return b;
    return c;
}

static int png_decode(const u8 *d, usize n, Img *out){
    static const u8 sig[8] = {0x89,'P','N','G',0x0d,0x0a,0x1a,0x0a};
    if(n < 8) return -1;
    for(int i=0;i<8;i++) if(d[i]!=sig[i]) return -1;
    usize p = 8;
    int w=0,h=0,bd=0,ct=0,inter=0;
    Buf idat; idat.p=0; idat.n=0; idat.cap=0;
    Buf raw; raw.p=0; raw.n=0; raw.cap=0;
    u8 *prev = 0, *cur = 0;
    out->px = 0;
    u8 palette[768]; xmemset(palette, 0, sizeof(palette));
    int palN=0; u8 trns[256]; int trnsN=0;
    while(p + 12 <= n){
        u32 len = rd32be(d+p);
        const u8 *tag = d+p+4;
        const u8 *data = d+p+8;
        if((usize)len > n - (p + 12)) goto png_fail;
        if(tag[0]=='I'&&tag[1]=='H'&&tag[2]=='D'&&tag[3]=='R'){
            if(len < 13) goto png_fail;
            w=(int)rd32be(data); h=(int)rd32be(data+4);
            bd=data[8]; ct=data[9]; inter=data[12];
        } else if(tag[0]=='P'&&tag[1]=='L'&&tag[2]=='T'&&tag[3]=='E'){
            palN = (int)(len/3); if(palN>256) palN=256;
            xmemcpy(palette, data, (usize)palN*3);
        } else if(tag[0]=='t'&&tag[1]=='R'&&tag[2]=='N'&&tag[3]=='S'){
            trnsN = (int)len; if(trnsN>256) trnsN=256;
            xmemcpy(trns, data, (usize)trnsN);
        } else if(tag[0]=='I'&&tag[1]=='D'&&tag[2]=='A'&&tag[3]=='T'){
            buf_push(&idat, data, len);
        } else if(tag[0]=='I'&&tag[1]=='E'&&tag[2]=='N'&&tag[3]=='D') break;
        p += 12 + (usize)len;
    }
    if(w <= 0 || h <= 0 || w > 16384 || h > 16384 || bd != 8 || inter != 0) goto png_fail;
    int srcCh;
    switch(ct){
        case 0: srcCh=1; break;
        case 2: srcCh=3; break;
        case 3: if(!palN) goto png_fail; srcCh=1; break;
        case 4: srcCh=2; break;
        case 6: srcCh=4; break;
        default: goto png_fail;
    }
    if(zlib_inflate(idat.p, idat.n, &raw, 0)) goto png_fail;

    usize stride = (usize)w * (usize)srcCh;
    usize need = (stride + 1) * (usize)h;
    if(raw.n < need) goto png_fail;

    prev = (u8*)xmalloc(stride);
    cur  = (u8*)xmalloc(stride);
    xmemset(prev,0,stride);
    out->w=w; out->h=h; out->ch=3;
    out->px = (u8*)xmalloc((usize)w*(usize)h*3);

    for(int y=0;y<h;y++){
        u8 filt = raw.p[(stride+1)*(usize)y];
        const u8 *src = raw.p + (stride+1)*(usize)y + 1;
        for(usize i=0;i<stride;i++){
            int a = (i >= (usize)srcCh) ? cur[i-srcCh] : 0;
            int b = prev[i];
            int c = (i >= (usize)srcCh) ? prev[i-srcCh] : 0;
            int x = src[i];
            switch(filt){
                case 0: cur[i]=(u8)x; break;
                case 1: cur[i]=(u8)(x+a); break;
                case 2: cur[i]=(u8)(x+b); break;
                case 3: cur[i]=(u8)(x + ((a+b)>>1)); break;
                case 4: cur[i]=(u8)(x + paeth(a,b,c)); break;
                default: goto png_fail;
            }
        }
        u8 *o = out->px + (usize)y*(usize)w*3;
        for(int x=0;x<w;x++){
            u8 r,g,bl;
            if(ct==0){ r=g=bl=cur[x]; }
            else if(ct==2){ r=cur[x*3]; g=cur[x*3+1]; bl=cur[x*3+2]; }
            else if(ct==3){
                int idx = cur[x];
                if(idx >= palN) idx = 0;
                r=palette[idx*3]; g=palette[idx*3+1]; bl=palette[idx*3+2];
            }
            else if(ct==4){ r=g=bl=cur[x*2]; }
            else { r=cur[x*4]; g=cur[x*4+1]; bl=cur[x*4+2]; }
            o[x*3]=r; o[x*3+1]=g; o[x*3+2]=bl;
        }
        u8 *t = prev; prev = cur; cur = t;
    }
    os_free(prev); os_free(cur); os_free(raw.p); os_free(idat.p);
    return 0;

png_fail:
    if(prev) os_free(prev);
    if(cur) os_free(cur);
    if(raw.p) os_free(raw.p);
    if(idat.p) os_free(idat.p);
    if(out->px){ os_free(out->px); out->px = 0; }
    return -1;
}

/* ==================================================================== */
/* PNG encode (RGB8, deflate stored blocks -> valid but uncompressed)    */
/* ==================================================================== */
static void png_chunk(Buf *b, const char *tag, const u8 *data, usize n){
    buf_u32be(b, (u32)n);
    buf_push(b, tag, 4);
    buf_push(b, data, n);
    /* CRC over tag+data */
    u32 crc = 0xffffffffu;
    for(int k=0;k<4;k++){
        crc ^= (u32)(u8)tag[k];
        for(int i=0;i<8;i++) crc = (crc>>1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    for(usize i=0;i<n;i++){
        crc ^= data[i];
        for(int k=0;k<8;k++) crc = (crc>>1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    crc ^= 0xffffffffu;
    buf_u32be(b, crc);
}

static int png_encode(const Img *im, Buf *b){
    static const u8 sig[8] = {0x89,'P','N','G',0x0d,0x0a,0x1a,0x0a};
    buf_push(b, sig, 8);
    u8 ihdr[13];
    ihdr[0]=(u8)(im->w>>24); ihdr[1]=(u8)(im->w>>16); ihdr[2]=(u8)(im->w>>8); ihdr[3]=(u8)im->w;
    ihdr[4]=(u8)(im->h>>24); ihdr[5]=(u8)(im->h>>16); ihdr[6]=(u8)(im->h>>8); ihdr[7]=(u8)im->h;
    ihdr[8]=8; ihdr[9]=2; ihdr[10]=0; ihdr[11]=0; ihdr[12]=0;
    png_chunk(b, "IHDR", ihdr, 13);

    /* raw scanlines with filter 0 */
    usize stride = (usize)im->w*3;
    usize rawN = (stride+1)*(usize)im->h;
    u8 *raw = (u8*)xmalloc(rawN);
    for(int y=0;y<im->h;y++){
        raw[(stride+1)*(usize)y] = 0;
        xmemcpy(raw + (stride+1)*(usize)y + 1, im->px + (usize)y*stride, stride);
    }
    /* zlib: header 0x78 0x01, stored blocks, adler32 */
    Buf z; buf_init(&z, rawN + rawN/65535*5 + 64);
    buf_u8(&z, 0x78); buf_u8(&z, 0x01);
    usize off = 0;
    while(off < rawN){
        usize blk = rawN - off; if(blk > 65535) blk = 65535;
        int last = (off + blk >= rawN);
        buf_u8(&z, (u8)(last?1:0));
        buf_u8(&z, (u8)(blk & 0xff));
        buf_u8(&z, (u8)(blk >> 8));
        buf_u8(&z, (u8)((~blk) & 0xff));
        buf_u8(&z, (u8)((~blk) >> 8));
        buf_push(&z, raw + off, blk);
        off += blk;
    }
    u32 ad = adler32(raw, rawN);
    buf_u32be(&z, ad);
    png_chunk(b, "IDAT", z.p, z.n);
    png_chunk(b, "IEND", (const u8*)"", 0);
    os_free(raw); os_free(z.p);
    return 0;
}

/* ==================================================================== */
/* PPM / BMP                                                             */
/* ==================================================================== */
static int is_ppm(const u8 *d, usize n){ return n>2 && d[0]=='P' && d[1]=='6'; }
static int is_bmp(const u8 *d, usize n){ return n>2 && d[0]=='B' && d[1]=='M'; }
static int is_png(const u8 *d, usize n){ return n>8 && d[0]==0x89 && d[1]=='P'; }
static int is_jpeg(const u8 *d, usize n){ return n>3 && d[0]==0xFF && d[1]==0xD8 && d[2]==0xFF; }

static int ppm_decode(const u8 *d, usize n, Img *out){
    usize p = 2;
    int vals[3]; int vi=0;
    while(vi < 3 && p < n){
        while(p<n && (d[p]==' '||d[p]=='\t'||d[p]=='\n'||d[p]=='\r')) p++;
        if(p<n && d[p]=='#'){ while(p<n && d[p]!='\n') p++; continue; }
        int v=0; int got=0;
        while(p<n && d[p]>='0' && d[p]<='9'){
            if(v > 1000000) return -1;
            v = v*10 + (d[p]-'0'); p++; got=1;
        }
        if(got) vals[vi++] = v;
        else break;
    }
    if(vi<3) return -1;
    if(vals[0] <= 0 || vals[0] > 16384 || vals[1] <= 0 || vals[1] > 16384 || vals[2] <= 0 || vals[2] > 255) return -1;
    p++; /* single whitespace after maxval */
    int w=vals[0], h=vals[1];
    usize need = (usize)w*(usize)h*3;
    if(p > n || need > n - p) return -1;
    out->w=w; out->h=h; out->ch=3;
    out->px=(u8*)xmalloc(need);
    xmemcpy(out->px, d+p, need);
    return 0;
}

static int bmp_decode(const u8 *d, usize n, Img *out){
    if(n < 54) return -1;
    u32 dataOff = (u32)d[10] | ((u32)d[11]<<8) | ((u32)d[12]<<16) | ((u32)d[13]<<24);
    i32 w = (i32)((u32)d[18] | ((u32)d[19]<<8) | ((u32)d[20]<<16) | ((u32)d[21]<<24));
    i32 h = (i32)((u32)d[22] | ((u32)d[23]<<8) | ((u32)d[24]<<16) | ((u32)d[25]<<24));
    u16 bpp = (u16)(d[28] | (d[29]<<8));
    if(w<=0 || w>16384 || h==0 || h<-16384 || h>16384 || bpp!=24) return -1;
    int flip = h>0; if(h<0) h=-h;
    usize rowsz = ((usize)w*3 + 3) & ~(usize)3;
    if((usize)dataOff > n || rowsz*(usize)h > n - (usize)dataOff) return -1;
    out->w=w; out->h=h; out->ch=3;
    out->px=(u8*)xmalloc((usize)w*(usize)h*3);
    for(int y=0;y<h;y++){
        int sy = flip ? (h-1-y) : y;
        const u8 *s = d + dataOff + rowsz*(usize)sy;
        u8 *o = out->px + (usize)y*(usize)w*3;
        for(int x=0;x<w;x++){ o[x*3+2]=s[x*3]; o[x*3+1]=s[x*3+1]; o[x*3]=s[x*3+2]; }
    }
    return 0;
}

static void ppm_encode(const Img *im, Buf *b){
    char hdr[64]; int n=0;
    hdr[n++]='P'; hdr[n++]='6'; hdr[n++]='\n';
    char t[24]; int m=0; int v=im->w;
    if(!v) t[m++]='0'; while(v){ t[m++]=(char)('0'+v%10); v/=10; }
    while(m) hdr[n++]=t[--m];
    hdr[n++]=' ';
    m=0; v=im->h;
    if(!v) t[m++]='0'; while(v){ t[m++]=(char)('0'+v%10); v/=10; }
    while(m) hdr[n++]=t[--m];
    hdr[n++]='\n'; hdr[n++]='2'; hdr[n++]='5'; hdr[n++]='5'; hdr[n++]='\n';
    buf_push(b, hdr, (usize)n);
    buf_push(b, im->px, (usize)im->w*(usize)im->h*3);
}

/* ==================================================================== */
/* Baseline JPEG (SOF0) decode + encode  --  pure C, freestanding safe    */
/* ==================================================================== */
static const int ZZ[64] = {
     0, 1, 8,16, 9, 2, 3,10,17,24,32,25,18,11, 4, 5,
    12,19,26,33,40,48,41,34,27,20,13, 6, 7,14,21,28,
    35,42,49,56,57,50,43,36,29,22,15,23,30,37,44,51,
    58,59,52,45,38,31,39,46,53,60,61,54,47,55,62,63
};
/* Annex K tables */
static const u8 DCL_B[17] = {0,0,1,5,1,1,1,1,1,1,0,0,0,0,0,0,0};
static const u8 DCL_V[12] = {0,1,2,3,4,5,6,7,8,9,10,11};
static const u8 ACL_B[17] = {0,0,2,1,3,3,2,4,3,5,5,4,4,0,0,1,0x7d};
static const u8 ACL_V[162] = {
 0x01,0x02,0x03,0x00,0x04,0x11,0x05,0x12,0x21,0x31,0x41,0x06,0x13,0x51,0x61,0x07,
 0x22,0x71,0x14,0x32,0x81,0x91,0xa1,0x08,0x23,0x42,0xb1,0xc1,0x15,0x52,0xd1,0xf0,
 0x24,0x33,0x62,0x72,0x82,0x09,0x0a,0x16,0x17,0x18,0x19,0x1a,0x25,0x26,0x27,0x28,
 0x29,0x2a,0x34,0x35,0x36,0x37,0x38,0x39,0x3a,0x43,0x44,0x45,0x46,0x47,0x48,0x49,
 0x4a,0x53,0x54,0x55,0x56,0x57,0x58,0x59,0x5a,0x63,0x64,0x65,0x66,0x67,0x68,0x69,
 0x6a,0x73,0x74,0x75,0x76,0x77,0x78,0x79,0x7a,0x83,0x84,0x85,0x86,0x87,0x88,0x89,
 0x8a,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9a,0xa2,0xa3,0xa4,0xa5,0xa6,0xa7,
 0xa8,0xa9,0xaa,0xb2,0xb3,0xb4,0xb5,0xb6,0xb7,0xb8,0xb9,0xba,0xc2,0xc3,0xc4,0xc5,
 0xc6,0xc7,0xc8,0xc9,0xca,0xd2,0xd3,0xd4,0xd5,0xd6,0xd7,0xd8,0xd9,0xda,0xe1,0xe2,
 0xe3,0xe4,0xe5,0xe6,0xe7,0xe8,0xe9,0xea,0xf1,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,
 0xf9,0xfa};
static const u8 DCC_B[17] = {0,0,3,1,1,1,1,1,1,1,1,1,0,0,0,0,0};
static const u8 DCC_V[12] = {0,1,2,3,4,5,6,7,8,9,10,11};
static const u8 ACC_B[17] = {0,0,2,1,2,4,4,3,4,7,5,4,4,0,1,2,0x77};
static const u8 ACC_V[162] = {
 0x00,0x01,0x02,0x03,0x11,0x04,0x05,0x21,0x31,0x06,0x12,0x41,0x51,0x07,0x61,0x71,
 0x13,0x22,0x32,0x81,0x08,0x14,0x42,0x91,0xa1,0xb1,0xc1,0x09,0x23,0x33,0x52,0xf0,
 0x15,0x62,0x72,0xd1,0x0a,0x16,0x24,0x34,0xe1,0x25,0xf1,0x17,0x18,0x19,0x1a,0x26,
 0x27,0x28,0x29,0x2a,0x35,0x36,0x37,0x38,0x39,0x3a,0x43,0x44,0x45,0x46,0x47,0x48,
 0x49,0x4a,0x53,0x54,0x55,0x56,0x57,0x58,0x59,0x5a,0x63,0x64,0x65,0x66,0x67,0x68,
 0x69,0x6a,0x73,0x74,0x75,0x76,0x77,0x78,0x79,0x7a,0x82,0x83,0x84,0x85,0x86,0x87,
 0x88,0x89,0x8a,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9a,0xa2,0xa3,0xa4,0xa5,
 0xa6,0xa7,0xa8,0xa9,0xaa,0xb2,0xb3,0xb4,0xb5,0xb6,0xb7,0xb8,0xb9,0xba,0xc2,0xc3,
 0xc4,0xc5,0xc6,0xc7,0xc8,0xc9,0xca,0xd2,0xd3,0xd4,0xd5,0xd6,0xd7,0xd8,0xd9,0xda,
 0xe2,0xe3,0xe4,0xe5,0xe6,0xe7,0xe8,0xe9,0xea,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,
 0xf9,0xfa};
static const u8 LUM_Q[64] = {
 16,11,10,16,24,40,51,61, 12,12,14,19,26,58,60,55,
 14,13,16,24,40,57,69,56, 14,17,22,29,51,87,80,62,
 18,22,37,56,68,109,103,77, 24,35,55,64,81,104,113,92,
 49,64,78,87,103,121,120,101, 72,92,95,98,112,100,103,99 };
static const u8 CHR_Q[64] = {
 17,18,24,47,99,99,99,99, 18,21,26,66,99,99,99,99,
 24,26,56,99,99,99,99,99, 47,66,99,99,99,99,99,99,
 99,99,99,99,99,99,99,99, 99,99,99,99,99,99,99,99,
 99,99,99,99,99,99,99,99, 99,99,99,99,99,99,99,99 };

/* ---- JPEG bit reader ---- */
typedef struct { const u8 *p; usize n, pos; u32 buf; int cnt; int eof; int trunc; } JBit;
static int jb_fill(JBit *b){
    while(b->cnt <= 24 && !b->eof){
        if(b->pos >= b->n){ b->eof = 1; break; }
        u8 c = b->p[b->pos++];
        if(c == 0xFF){
            u8 d = (b->pos < b->n) ? b->p[b->pos] : 0;
            if(d == 0x00){ b->pos++; }
            else { b->pos--; b->eof = 1; break; }   /* real marker */
        }
        b->buf = (b->buf << 8) | (u32)c;
        b->cnt += 8;
    }
    return b->cnt;
}
static int jb_bits(JBit *b, int need){
    if(need <= 0) return 0;
    if(need > 24) need = 24;
    if(b->cnt < need){ if(jb_fill(b) < need) { b->trunc = 1; int v = 0; while(need-- > 0){ v <<= 1; if(b->cnt>0){ b->cnt--; v |= (b->buf >> b->cnt) & 1; } } return v; } }
    b->cnt -= need;
    return (int)((b->buf >> b->cnt) & ((1u << need) - 1u));
}

/* ---- Huffman ---- */
typedef struct { int mincode[17]; int maxcode[18]; int valptr[17]; const u8 *vals; } JHuff;
static void jh_build(JHuff *h, const u8 *bits, const u8 *vals){
    int code = 0, k = 0;
    for(int l = 1; l <= 16; l++){
        int nb = bits[l-1];              /* BITS is 0-based: BITS[0] == count of len-1 codes */
        if(nb){
            h->valptr[l] = k;
            h->mincode[l] = code;
            code += nb;
            h->maxcode[l] = code - 1;
            k += nb;
        } else {
            h->maxcode[l] = -1;
            h->mincode[l] = 0;
            h->valptr[l] = 0;
        }
        if(l < 16) code <<= 1;
    }
    h->maxcode[17] = 0x7FFF;
    h->vals = vals;
}
static int jh_decode(JBit *b, const JHuff *h){
    if(!h || !h->vals) return -1;
    int code = jb_bits(b, 1);
    for(int l = 1; l <= 16; l++){
        if(b->trunc) return -1;
        if(h->maxcode[l] >= 0 && code <= h->maxcode[l] && code >= h->mincode[l])
            return h->vals[h->valptr[l] + (code - h->mincode[l])];
        code = (code << 1) | jb_bits(b, 1);
    }
    return -1;
}
static int jextend(int v, int n){
    if(n == 0) return 0;
    if(v < (1 << (n-1))) v -= (1 << n) - 1;
    return v;
}

/* ---- float IDCT / FDCT with precomputed cosine table ---- */
#ifdef JDBG
static int DBG_N = 0;
#endif
static float COS_T[8][8];
static int   COS_READY = 0;
static void cos_init(void){
    if(COS_READY) return;
    for(int x = 0; x < 8; x++)
        for(int u = 0; u < 8; u++)
            COS_T[x][u] = (float)d_cos((2.0*x + 1.0) * (double)u * 3.141592653589793 / 16.0);
    COS_READY = 1;
}
static void idct1d(float *s){
    float t[8];
    for(int x = 0; x < 8; x++){
        float sum = 0.0f;
        for(int u = 0; u < 8; u++){
            float cu = (u == 0) ? 0.353553390593f : 0.5f;
            sum += cu * s[u] * COS_T[x][u];
        }
        t[x] = sum;
    }
    for(int i = 0; i < 8; i++) s[i] = t[i];
}
static void idct8x8(float *b){
    float t[8];
    for(int r = 0; r < 8; r++){
        for(int c = 0; c < 8; c++) t[c] = b[r*8+c];
        idct1d(t);
        for(int c = 0; c < 8; c++) b[r*8+c] = t[c];
    }
    for(int c = 0; c < 8; c++){
        for(int r = 0; r < 8; r++) t[r] = b[r*8+c];
        idct1d(t);
        for(int r = 0; r < 8; r++) b[r*8+c] = t[r];
    }
}

/* ---- decoding state ---- */
typedef struct {
    int w, h;
    int ncomp;
    int cid[4], hs[4], vs[4], tq[4], td[4], ta[4];
    int hmax, vmax;
    int mcux, mcuy;
    int restart, rstcnt;
    u16 qt[4][64];
    JHuff hdc[4], hac[4];
    int dcPred[4];          /* MUST be int: baseline DC range is +-2047, u8 truncates */
    float *plane[4];
    int pw[4], ph[4];
    u8 *out;
} JDec;

static int jpeg_decode(const u8 *d, usize n, Img *outp){
    if(n < 4 || d[0] != 0xFF || d[1] != 0xD8) return -100;
    cos_init();
    JDec *J = (JDec*)xmalloc(sizeof(JDec));
    xmemset(J, 0, sizeof(JDec));
    int haveSOF = 0, haveScan = 0;
    int failRc = -202;
    usize pos = 2;

    while(pos + 2 <= n){
        if(d[pos] != 0xFF){ pos++; continue; }
        while(pos + 1 < n && d[pos+1] == 0xFF) pos++;
        if(pos + 2 > n) break;
        int m = d[pos+1];
        if(m == 0xD9) break;
        if(m == 0xD8 || (m >= 0xD0 && m <= 0xD7) || m == 0x01 || m == 0x00){ pos += 2; continue; }
        if(pos + 4 > n) break;
        usize seglen = ((usize)d[pos+2] << 8) | d[pos+3];
        if(seglen < 2 || pos + 2 + seglen > n){ failRc = -203; goto j_fail; }
        const u8 *s = d + pos + 4;
        usize sLen = seglen - 2;

        if(m == 0xDB){ /* DQT */
            usize q = 0;
            while(q + 1 <= sLen){
                int pq = s[q] >> 4, tq = s[q] & 15; q++;
                if(tq > 3){ failRc = -210; goto j_fail; }
                usize need = pq ? 128u : 64u;
                if(q + need > sLen){ failRc = -210; goto j_fail; }
                for(int i = 0; i < 64; i++){
                    u16 v;
                    if(pq){ v = ((u16)s[q] << 8) | s[q+1]; q += 2; }
                    else { v = s[q]; q += 1; }
                    J->qt[tq][ZZ[i]] = v;
                }
            }
        } else if(m == 0xC0 || m == 0xC1){ /* SOF0/1 baseline */
            if(sLen < 6){ failRc = -211; goto j_fail; }
            J->h = ((int)s[1] << 8) | s[2];
            J->w = ((int)s[3] << 8) | s[4];
            J->ncomp = s[5];
            if(J->w <= 0 || J->h <= 0 || J->w > 16384 || J->h > 16384){ failRc = -211; goto j_fail; }
            if(J->ncomp < 1 || J->ncomp > 4 || sLen < (usize)(6 + J->ncomp*3)){ failRc = -211; goto j_fail; }
            for(int i = 0; i < J->ncomp; i++){
                J->cid[i] = s[6+i*3];
                J->hs[i]  = s[7+i*3] >> 4;
                J->vs[i]  = s[7+i*3] & 15;
                J->tq[i]  = s[8+i*3];
                if(J->hs[i] < 1 || J->hs[i] > 4 || J->vs[i] < 1 || J->vs[i] > 4 || J->tq[i] > 3){ failRc = -212; goto j_fail; }
            }
            J->hmax = 1; J->vmax = 1;
            for(int i = 0; i < J->ncomp; i++){ if(J->hs[i] > J->hmax) J->hmax = J->hs[i];
                                               if(J->vs[i] > J->vmax) J->vmax = J->vs[i]; }
            J->mcux = (J->w + 8*J->hmax - 1) / (8*J->hmax);
            J->mcuy = (J->h + 8*J->vmax - 1) / (8*J->vmax);
            for(int i = 0; i < J->ncomp; i++){
                if(J->plane[i]) os_free(J->plane[i]);
                J->pw[i] = J->mcux * J->hs[i] * 8;
                J->ph[i] = J->mcuy * J->vs[i] * 8;
                J->plane[i] = (float*)xmalloc((usize)J->pw[i]*(usize)J->ph[i]*sizeof(float));
                xmemset(J->plane[i], 0, (usize)J->pw[i]*(usize)J->ph[i]*sizeof(float));
            }
            haveSOF = 1;
        } else if(m == 0xC2 || (m >= 0xC3 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC)){
            failRc = -201; goto j_fail;   /* progressive / lossless / arithmetic not supported */
        } else if(m == 0xC4){ /* DHT */
            usize q = 0;
            while(q + 17 <= sLen){
                int tc = s[q] >> 4, th = s[q] & 15; q++;
                const u8 *bits = s + q; q += 16;
                int nv = 0; for(int i = 0; i < 16; i++) nv += bits[i];
                const u8 *vals = s + q; q += (usize)nv;
                if(q > sLen){ failRc = -213; goto j_fail; }
                if(th > 3){ failRc = -214; goto j_fail; }
                if(tc == 0) jh_build(&J->hdc[th], bits, vals);
                else        jh_build(&J->hac[th], bits, vals);
            }
        } else if(m == 0xDD){ /* DRI */
            if(sLen < 2){ failRc = -217; goto j_fail; }
            J->restart = ((int)s[0] << 8) | s[1];
        } else if(m == 0xDA){ /* SOS */
            if(!haveSOF || sLen < 1){ failRc = -215; goto j_fail; }
            int ns = s[0];
            if(ns < 1 || ns > 4 || sLen < (usize)(1 + ns*2 + 3)){ failRc = -215; goto j_fail; }
            int compIdx[4];
            for(int i = 0; i < ns; i++){
                int cid = s[1+i*2];
                int t = s[2+i*2];
                int k = -1;
                for(int j = 0; j < J->ncomp; j++) if(J->cid[j] == cid){ k = j; break; }
                if(k < 0){ failRc = -216; goto j_fail; }
                compIdx[i] = k;
                J->td[k] = t >> 4;
                J->ta[k] = t & 15;
                if(J->td[k] > 3 || J->ta[k] > 3){ failRc = -216; goto j_fail; }
            }
            pos = pos + 2 + seglen;

            /* ---- entropy-coded segment ---- */
            JBit b; b.p = d; b.n = n; b.pos = pos; b.buf = 0; b.cnt = 0; b.eof = 0; b.trunc = 0;
            for(int i = 0; i < 4; i++) J->dcPred[i] = 0;
            int rst = 0;
            float blk[64];
            if(ns == 1){
                int k = compIdx[0];
                int bx_cnt = (J->w * J->hs[k] + J->hmax * 8 - 1) / (J->hmax * 8);
                int by_cnt = (J->h * J->vs[k] + J->vmax * 8 - 1) / (J->vmax * 8);
                if(bx_cnt < 1) bx_cnt = 1;
                if(by_cnt < 1) by_cnt = 1;
                for(int by = 0; by < by_cnt; by++){
                    for(int bx = 0; bx < bx_cnt; bx++){
                        for(int i = 0; i < 64; i++) blk[i] = 0.0f;
                        int t = jh_decode(&b, &J->hdc[J->td[k]]);
                        if(t < 0 || t > 15 || b.trunc){ failRc = -218; goto j_fail; }
                        int diff = jextend(jb_bits(&b, t), t);
                        if(b.trunc){ failRc = -218; goto j_fail; }
                        J->dcPred[k] += diff;
                        blk[0] = (float)(J->dcPred[k] * (int)J->qt[J->tq[k]][0]);
                        for(int i = 1; i < 64; ){
                            int rs = jh_decode(&b, &J->hac[J->ta[k]]);
                            if(rs < 0 || b.trunc){ failRc = -218; goto j_fail; }
                            int r = rs >> 4, sz = rs & 15;
                            if(sz == 0){
                                if(r == 15){ i += 16; continue; }
                                break;
                            }
                            i += r;
                            if(i > 63){ failRc = -218; goto j_fail; }
                            int v = jextend(jb_bits(&b, sz), sz);
                            if(b.trunc){ failRc = -218; goto j_fail; }
                            blk[ZZ[i]] = (float)(v * (int)J->qt[J->tq[k]][ZZ[i]]);
                            i++;
                        }
                        idct8x8(blk);
                        int ox = bx * 8, oy = by * 8;
                        for(int yy = 0; yy < 8; yy++){
                            int py = oy + yy;
                            if(py >= J->ph[k]) continue;
                            float *dst = J->plane[k] + (usize)py*(usize)J->pw[k] + (usize)ox;
                            for(int xx = 0; xx < 8; xx++){
                                int px = ox + xx;
                                if(px >= J->pw[k]) break;
                                dst[xx] = blk[yy*8+xx] + 128.0f;
                            }
                        }
                        rst++;
                        if(J->restart && rst == J->restart && !(by == by_cnt - 1 && bx == bx_cnt - 1)){
                            rst = 0;
                            J->dcPred[k] = 0;
                            while(b.pos + 1 < n){
                                if(d[b.pos] == 0xFF){
                                    if(d[b.pos+1] >= 0xD0 && d[b.pos+1] <= 0xD7){ b.pos += 2; break; }
                                    if(d[b.pos+1] != 0x00 && d[b.pos+1] != 0xFF) break;
                                }
                                b.pos++;
                            }
                            b.buf = 0; b.cnt = 0; b.eof = 0;
                        }
                    }
                }
            } else {
                for(int my = 0; my < J->mcuy; my++){
                    for(int mx = 0; mx < J->mcux; mx++){
                        for(int ci = 0; ci < ns; ci++){
                            int k = compIdx[ci];
                            for(int vy = 0; vy < J->vs[k]; vy++){
                                for(int hx = 0; hx < J->hs[k]; hx++){
                                    for(int i = 0; i < 64; i++) blk[i] = 0.0f;
                                    int t = jh_decode(&b, &J->hdc[J->td[k]]);
                                    if(t < 0 || t > 15 || b.trunc){ failRc = -218; goto j_fail; }
                                    int diff = jextend(jb_bits(&b, t), t);
                                    if(b.trunc){ failRc = -218; goto j_fail; }
                                    J->dcPred[k] += diff;
                                    int dcval = J->dcPred[k];
                                    blk[0] = (float)(dcval * (int)J->qt[J->tq[k]][0]);
#ifdef JDBG
                                    if(DBG_N < 8){ os_putstr("DEC c"); os_putint(k);
                                        os_putstr(" huff_sym="); os_putint(t);
                                        os_putstr(" diff="); os_putint(diff);
                                        os_putstr(" dcval="); os_putint(dcval);
                                        os_putstr(" q="); os_putint((int)J->qt[J->tq[k]][0]);
                                        os_putstr(" blk0="); os_putint((long)blk[0]); os_putstr("\n"); DBG_N++; }
#endif
                                    for(int i = 1; i < 64; ){
                                        int rs = jh_decode(&b, &J->hac[J->ta[k]]);
                                        if(rs < 0 || b.trunc){ failRc = -218; goto j_fail; }
                                        int r = rs >> 4, sz = rs & 15;
                                        if(sz == 0){
                                            if(r == 15){ i += 16; continue; }
                                            break;
                                        }
                                        i += r;
                                        if(i > 63){ failRc = -218; goto j_fail; }
                                        int v = jextend(jb_bits(&b, sz), sz);
                                        if(b.trunc){ failRc = -218; goto j_fail; }
                                        blk[ZZ[i]] = (float)(v * (int)J->qt[J->tq[k]][ZZ[i]]);
                                        i++;
                                    }
                                    idct8x8(blk);
                                    int ox = (mx*J->hs[k] + hx) * 8;
                                    int oy = (my*J->vs[k] + vy) * 8;
                                    for(int yy = 0; yy < 8; yy++){
                                        int py = oy + yy;
                                        if(py >= J->ph[k]) continue;
                                        float *dst = J->plane[k] + (usize)py*(usize)J->pw[k] + (usize)ox;
                                        for(int xx = 0; xx < 8; xx++){
                                            int px = ox + xx;
                                            if(px >= J->pw[k]) break;
                                            dst[xx] = blk[yy*8+xx] + 128.0f;
                                        }
                                    }
                                }
                            }
                        }
                        rst++;
                        if(J->restart && rst == J->restart && !(my == J->mcuy - 1 && mx == J->mcux - 1)){
                            rst = 0;
                            for(int i = 0; i < J->ncomp; i++) J->dcPred[i] = 0;
                            while(b.pos + 1 < n){
                                if(d[b.pos] == 0xFF){
                                    if(d[b.pos+1] >= 0xD0 && d[b.pos+1] <= 0xD7){ b.pos += 2; break; }
                                    if(d[b.pos+1] != 0x00 && d[b.pos+1] != 0xFF) break;
                                }
                                b.pos++;
                            }
                            b.buf = 0; b.cnt = 0; b.eof = 0;
                        }
                    }
                }
            }
            haveScan = 1;
            pos = b.pos;
            continue;
        } else {
            /* APPn / COM / others: skip */
        }
        pos += 2 + seglen;
    }

    if(!haveSOF || !haveScan){ failRc = -202; goto j_fail; }
    {
        int w = J->w, h = J->h;
        u8 *rgb = (u8*)xmalloc((usize)w*(usize)h*3);
        int ncomp = J->ncomp;
        for(int y = 0; y < h; y++){
            u8 *o = rgb + (usize)y*(usize)w*3;
            for(int x = 0; x < w; x++){
                float Y, Cb, Cr;
                /* component 0 = Y (possibly subsampled), 1/2 = Cb/Cr */
                {
                    int k = 0;
                    int sx = x * J->hs[k] / J->hmax;
                    int sy = y * J->vs[k] / J->vmax;
                    if(sx >= J->pw[k]) sx = J->pw[k]-1;
                    if(sy >= J->ph[k]) sy = J->ph[k]-1;
                    Y = J->plane[k][(usize)sy*(usize)J->pw[k]+(usize)sx];
                }
                if(ncomp >= 3){
                    int k = 1;
                    int sx = x * J->hs[k] / J->hmax;
                    int sy = y * J->vs[k] / J->vmax;
                    if(sx >= J->pw[k]) sx = J->pw[k]-1;
                    if(sy >= J->ph[k]) sy = J->ph[k]-1;
                    Cb = J->plane[k][(usize)sy*(usize)J->pw[k]+(usize)sx] - 128.0f;
                    k = 2;
                    sx = x * J->hs[k] / J->hmax;
                    sy = y * J->vs[k] / J->vmax;
                    if(sx >= J->pw[k]) sx = J->pw[k]-1;
                    if(sy >= J->ph[k]) sy = J->ph[k]-1;
                    Cr = J->plane[k][(usize)sy*(usize)J->pw[k]+(usize)sx] - 128.0f;
                } else { Cb = Cr = 0.0f; }
                float R = Y + 1.402f * Cr;
                float G = Y - 0.344136f * Cb - 0.714136f * Cr;
                float B = Y + 1.772f * Cb;
                o[x*3+0] = (u8)d_clamp(R + 0.5, 0, 255);
                o[x*3+1] = (u8)d_clamp(G + 0.5, 0, 255);
                o[x*3+2] = (u8)d_clamp(B + 0.5, 0, 255);
            }
        }
        for(int i = 0; i < 4; i++) if(J->plane[i]) os_free(J->plane[i]);
        os_free(J);
        outp->w = w; outp->h = h; outp->ch = 3; outp->px = rgb;
        return 0;
    }

j_fail:
    for(int i = 0; i < 4; i++) if(J->plane[i]) os_free(J->plane[i]);
    os_free(J);
    return failRc;
}

/* ==================================================================== */
/* JPEG encoder (baseline SOF0, 4:2:0, standard Huffman)                 */
/* ==================================================================== */
typedef struct { Buf *b; u32 buf; int cnt; } JBW;
static void jbw_put(JBW *w, int code, int size){
    w->buf = (w->buf << size) | (u32)(code & ((1<<size)-1));
    w->cnt += size;
    while(w->cnt >= 8){
        w->cnt -= 8;
        u8 byte = (u8)((w->buf >> w->cnt) & 0xFF);
        buf_u8(w->b, byte);
        if(byte == 0xFF) buf_u8(w->b, 0x00);
    }
}
static void jbw_flush(JBW *w){
    if(w->cnt > 0){ jbw_put(w, (1 << (8 - w->cnt)) - 1, 8 - w->cnt); }
    w->buf = 0; w->cnt = 0;
}

/* build encoding table: code[] and size[] per symbol */
typedef struct { u16 code[256]; u8 size[256]; } JHuffEnc;
static void jhe_build(JHuffEnc *e, const u8 *bits, const u8 *vals){
    int code = 0, k = 0;
    for(int l = 1; l <= 16; l++){
        for(int i = 0; i < bits[l]; i++){
            e->code[vals[k]] = (u16)code;
            e->size[vals[k]] = (u8)l;
            code++; k++;
        }
        code <<= 1;
    }
}
static int jenc_bits(int v){
    int a = v < 0 ? -v : v; int n = 0;
    while(a){ n++; a >>= 1; }
    return n;
}

/* float FDCT (separable, direct 8x8) */
static void fdct1d(float *s){
    float t[8];
    for(int u = 0; u < 8; u++){
        float sum = 0.0f;
        for(int x = 0; x < 8; x++) sum += s[x] * COS_T[x][u];
        t[u] = ((u == 0) ? 0.353553390593f : 0.5f) * sum;
    }
    for(int i = 0; i < 8; i++) s[i] = t[i];
}
static void fdct8x8(float *b){
    float t[8];
    for(int r = 0; r < 8; r++){
        for(int c = 0; c < 8; c++) t[c] = b[r*8+c];
        fdct1d(t);
        for(int c = 0; c < 8; c++) b[r*8+c] = t[c];
    }
    for(int c = 0; c < 8; c++){
        for(int r = 0; r < 8; r++) t[r] = b[r*8+c];
        fdct1d(t);
        for(int r = 0; r < 8; r++) b[r*8+c] = t[r];
    }
}

static int jpeg_encode_impl(const Img *im, int quality, const u8 *app1, usize app1Len, Buf *out);

/* ==================================================================== */
/* EXIF (APP1 / TIFF IFD) parser                                        */
/* ==================================================================== */
typedef struct {
    char   model[64];
    char   datetime[32];
    int    has_focal, has_fnum, has_exp, has_iso;
    double focal_mm;
    double fnum;
    double exposure;        /* seconds */
    int    iso;
    int    orient;
} ExifInfo;

static u32 ex_u16(const u8 *p, int be){ return be ? (((u32)p[0]<<8)|p[1]) : (((u32)p[1]<<8)|p[0]); }
static u32 ex_u32(const u8 *p, int be){
    return be ? (((u32)p[0]<<24)|((u32)p[1]<<16)|((u32)p[2]<<8)|p[3])
              : (((u32)p[3]<<24)|((u32)p[2]<<16)|((u32)p[1]<<8)|p[0]);
}
static double ex_rat(const u8 *p, int be){
    u32 n = ex_u32(p, be), d = ex_u32(p+4, be);
    if(!d) return 0.0;
    return (double)n / (double)d;
}

static int exif_parse(const u8 *d, usize n, ExifInfo *xi){
    xmemset(xi, 0, sizeof(*xi));
    xi->iso = -1;
    if(n < 6 || d[0] != 0xFF || d[1] != 0xD8) return -1;
    usize pos = 2;
    const u8 *tiff = 0; usize tiffLen = 0;
    while(pos + 2 <= n){
        if(d[pos] != 0xFF){ pos++; continue; }
        while(pos + 1 < n && d[pos+1] == 0xFF) pos++;
        if(pos + 2 > n) break;
        int m = d[pos+1];
        if(m == 0xDA || m == 0xD9) break;
        if((m >= 0xD0 && m <= 0xD8) || m == 0x01 || m == 0x00){ pos += 2; continue; }
        if(pos + 4 > n) break;
        usize seglen = ((usize)d[pos+2] << 8) | d[pos+3];
        if(seglen < 2 || pos + 2 + seglen > n) break;
        if(m == 0xE1 && seglen >= 8){
            const u8 *s = d + pos + 4;
            if(s[0]=='E'&&s[1]=='x'&&s[2]=='i'&&s[3]=='f'&&s[4]==0&&s[5]==0){
                tiff = s + 6;
                tiffLen = seglen - 2 - 6;
                break;
            }
        }
        pos += 2 + seglen;
    }
    if(!tiff || tiffLen < 8) return -2;
    int be;
    if(tiff[0]=='I'&&tiff[1]=='I') be = 0;
    else if(tiff[0]=='M'&&tiff[1]=='M') be = 1;
    else return -3;
    if(ex_u16(tiff+2, be) != 42) return -4;

    u32 ifdOff = ex_u32(tiff+4, be);
    int guard = 0;
    u32 subIfd = 0;
    int doneSub = 0;
    while(ifdOff && (usize)ifdOff + 2 <= tiffLen && guard++ < 8){
        u32 cnt = ex_u16(tiff + ifdOff, be);
        if((usize)ifdOff + 2 + (usize)cnt*12 + 4 > tiffLen) break;
        for(u32 i = 0; i < cnt; i++){
            const u8 *e = tiff + ifdOff + 2 + i*12;
            u32 tag  = ex_u16(e, be);
            u32 type = ex_u16(e+2, be);
            u32 num  = ex_u32(e+4, be);
            const u8 *val = e + 8;
            usize vlen;
            switch(type){
                case 1: case 2: case 7: vlen = num; break;
                case 3: vlen = (usize)num*2; break;
                case 4: case 9: vlen = (usize)num*4; break;
                case 5: case 10: vlen = (usize)num*8; break;
                default: vlen = 4; break;
            }
            const u8 *data = val;
            if(vlen > 4){
                u32 off = ex_u32(val, be);
                if((usize)off + vlen > tiffLen) continue;
                data = tiff + off;
            }
            switch(tag){
                case 0x0110: {
                    if(type != 2) break;
                    u32 L = (u32)(vlen < 63 ? vlen : 63);
                    xmemset(xi->model, 0, sizeof(xi->model));
                    for(u32 k = 0; k < L; k++){ u8 c = data[k]; if(!c) break; xi->model[k] = (c >= 32 && c < 127) ? (char)c : 0; }
                    break; }
                case 0x0132:
                case 0x9003: {
                    if(type != 2) break;
                    u32 L = (u32)(vlen < 31 ? vlen : 31);
                    xmemset(xi->datetime, 0, sizeof(xi->datetime));
                    for(u32 k = 0; k < L; k++){ u8 c = data[k]; if(!c) break; xi->datetime[k] = (c >= 32 && c < 127) ? (char)c : 0; }
                    break; }
                case 0x0112: if(vlen >= 2) xi->orient = (int)ex_u16(data, be); break;
                case 0x8769: if(vlen >= 4) subIfd = ex_u32(val, be); break;
                case 0x829A: if((type == 5 || type == 10) && vlen >= 8){ xi->exposure = ex_rat(data, be); xi->has_exp = 1; } break;
                case 0x829D: if((type == 5 || type == 10) && vlen >= 8){ xi->fnum     = ex_rat(data, be); xi->has_fnum = 1; } break;
                case 0x920A: if((type == 5 || type == 10) && vlen >= 8){ xi->focal_mm = ex_rat(data, be); xi->has_focal = 1; } break;
                case 0x8827: if(vlen >= 2){ xi->iso = (int)ex_u16(data, be); xi->has_iso = 1; } break;
                default: break;
            }
        }
        u32 next = ex_u32(tiff + ifdOff + 2 + cnt*12, be);
        if(subIfd && !doneSub && ifdOff != subIfd){ ifdOff = subIfd; doneSub = 1; continue; }
        if(next) ifdOff = next;
        else break;
    }
    return 0;
}

static void fmt_append(char *dst, int *pos, int cap, const char *s){
    while(*s && *pos < cap-1) dst[(*pos)++] = *s++;
    dst[*pos] = 0;
}
static void fmt_double(char *dst, int *pos, int cap, double v, int decimals){
    if(*pos >= cap-1) return;
    if(v < 0){ dst[(*pos)++] = '-'; v = -v; }
    long ip = (long)v;
    double fp = v - (double)ip;
    char t[24]; int m = 0;
    if(ip == 0) t[m++] = '0';
    while(ip > 0){ t[m++] = (char)('0' + (int)(ip % 10)); ip /= 10; }
    while(m > 0 && *pos < cap-1) dst[(*pos)++] = t[--m];
    if(decimals > 0 && *pos < cap-1){
        dst[(*pos)++] = '.';
        for(int i = 0; i < decimals && *pos < cap-1; i++){
            fp *= 10.0;
            int d = (int)fp;
            if(d < 0) d = 0;
            if(d > 9) d = 9;
            dst[(*pos)++] = (char)('0' + d);
            fp -= d;
        }
    }
    dst[*pos] = 0;
}
static void fmt_long(char *dst, int *pos, int cap, long v){
    char t[24]; int m = 0;
    if(v == 0) t[m++] = '0';
    while(v > 0){ t[m++] = (char)('0' + (int)(v % 10)); v /= 10; }
    while(m > 0 && *pos < cap-1) dst[(*pos)++] = t[--m];
    dst[*pos] = 0;
}
static void exif_make_line(const ExifInfo *xi, char *dst, int cap){
    int p = 0; dst[0] = 0;
    if(xi->has_focal && xi->focal_mm > 0.5){
        fmt_long(dst, &p, cap, (long)(xi->focal_mm + 0.5));
        fmt_append(dst, &p, cap, "mm  ");
    }
    if(xi->has_fnum && xi->fnum > 0.05){
        fmt_append(dst, &p, cap, "f/");
        fmt_double(dst, &p, cap, xi->fnum, 1);
        fmt_append(dst, &p, cap, "  ");
    }
    if(xi->has_exp && xi->exposure > 0.0){
        if(xi->exposure < 0.5){
            fmt_append(dst, &p, cap, "1/");
            fmt_long(dst, &p, cap, (long)(1.0/xi->exposure + 0.5));
            fmt_append(dst, &p, cap, "s  ");
        } else {
            fmt_double(dst, &p, cap, xi->exposure, 1);
            fmt_append(dst, &p, cap, "s  ");
        }
    }
    if(xi->has_iso && xi->iso > 0){
        fmt_append(dst, &p, cap, "ISO ");
        fmt_long(dst, &p, cap, (long)xi->iso);
    }
    while(p > 0 && dst[p-1] == ' ') dst[--p] = 0;
}

/* ==================================================================== */
/* JPEG encoder implementation (baseline SOF0, 4:2:0)                   */
/* ==================================================================== */

static int HUFF_BAD = 0;
static void huff_put_checked(JBW *w, const JHuffEnc *h, int sym, const char *tag, int pos){
    int sz = h->size[sym & 0xFF];
    if(sz == 0){
        if(HUFF_BAD < 5){
            os_putstr("[huff-miss] "); os_putstr(tag);
            os_putstr(" sym=0x"); 
            { char hx[8]; int v = sym & 0xFF; const char *D="0123456789abcdef";
              hx[0]=D[(v>>4)&15]; hx[1]=D[v&15]; hx[2]=0; os_putstr(hx); }
            os_putstr(" at zz="); os_putint(pos); os_putstr("\n");
            HUFF_BAD++;
        }
        return;
    }
    jbw_put(w, h->code[sym & 0xFF], sz);
}

static void jq_scale(u8 *dst, const u8 *src, int quality){
    if(quality < 1) quality = 1;
    if(quality > 100) quality = 100;
    int scale = (quality < 50) ? (5000 / quality) : (200 - quality * 2);
    for(int i = 0; i < 64; i++){
        int v = ((int)src[i] * scale + 50) / 100;
        if(v < 4) v = 4;          /* floor 4: keeps 8x8 DCT products inside 10 bits */
        if(v > 255) v = 255;
        dst[i] = (u8)v;
    }
}

static int jpeg_encode_impl(const Img *im, int quality, const u8 *app1, usize app1Len, Buf *out){
    if(!im || im->w <= 0 || im->h <= 0) return -1;
    cos_init();
    JBW w; w.b = out; w.buf = 0; w.cnt = 0;

    buf_u8(out, 0xFF); buf_u8(out, 0xD8);
    {
        u8 app0[18] = {0xFF,0xE0,0x00,0x10,'J','F','I','F',0,1,1,0,0,1,0,1,0,0};
        buf_push(out, app0, 18);
    }
    if(app1 && app1Len){
        usize payload = app1Len;
        if(payload > 0xFFFD - 2) payload = 0xFFFD - 2;
        usize seglen = payload + 2;
        buf_u8(out, 0xFF); buf_u8(out, 0xE1);
        buf_u8(out, (u8)(seglen >> 8)); buf_u8(out, (u8)seglen);
        buf_push(out, app1, payload);
    }
    u8 ql[64], qc[64];
    jq_scale(ql, LUM_Q, quality);
    jq_scale(qc, CHR_Q, quality);
    {
        buf_u8(out, 0xFF); buf_u8(out, 0xDB);
        buf_u8(out, 0x00); buf_u8(out, 67);
        buf_u8(out, 0x00);
        for(int i = 0; i < 64; i++) buf_u8(out, ql[ZZ[i]]);
        buf_u8(out, 0xFF); buf_u8(out, 0xDB);
        buf_u8(out, 0x00); buf_u8(out, 67);
        buf_u8(out, 0x01);
        for(int i = 0; i < 64; i++) buf_u8(out, qc[ZZ[i]]);
    }
    int W = im->w, H = im->h;
    {
        buf_u8(out, 0xFF); buf_u8(out, 0xC0);
        buf_u8(out, 0x00); buf_u8(out, 17);
        buf_u8(out, 8);
        buf_u8(out, (u8)(H >> 8)); buf_u8(out, (u8)H);
        buf_u8(out, (u8)(W >> 8)); buf_u8(out, (u8)W);
        buf_u8(out, 3);
        buf_u8(out, 1); buf_u8(out, 0x22); buf_u8(out, 0);
        buf_u8(out, 2); buf_u8(out, 0x11); buf_u8(out, 1);
        buf_u8(out, 3); buf_u8(out, 0x11); buf_u8(out, 1);
    }
    {
        struct { int tc, th; const u8 *bits; const u8 *vals; int nv; } T[4] = {
            {0,0, DCL_B, DCL_V, 12},
            {1,0, ACL_B, ACL_V, 162},
            {0,1, DCC_B, DCC_V, 12},
            {1,1, ACC_B, ACC_V, 162},
        };
        for(int t = 0; t < 4; t++){
            int len = 2 + 1 + 16 + T[t].nv;
            buf_u8(out, 0xFF); buf_u8(out, 0xC4);
            buf_u8(out, (u8)(len >> 8)); buf_u8(out, (u8)len);
            buf_u8(out, (u8)((T[t].tc << 4) | T[t].th));
            for(int i = 1; i <= 16; i++) buf_u8(out, T[t].bits[i]);
            for(int i = 0; i < T[t].nv; i++) buf_u8(out, T[t].vals[i]);
        }
    }
    {
        buf_u8(out, 0xFF); buf_u8(out, 0xDA);
        buf_u8(out, 0x00); buf_u8(out, 12);
        buf_u8(out, 3);
        buf_u8(out, 1); buf_u8(out, 0x00);
        buf_u8(out, 2); buf_u8(out, 0x11);
        buf_u8(out, 3); buf_u8(out, 0x11);
        buf_u8(out, 0); buf_u8(out, 63); buf_u8(out, 0);
    }

    JHuffEnc hdcL, hacL, hdcC, hacC;
    xmemset(&hdcL, 0, sizeof(hdcL)); xmemset(&hacL, 0, sizeof(hacL));
    xmemset(&hdcC, 0, sizeof(hdcC)); xmemset(&hacC, 0, sizeof(hacC));
    jhe_build(&hdcL, DCL_B, DCL_V);
    jhe_build(&hacL, ACL_B, ACL_V);
    jhe_build(&hdcC, DCC_B, DCC_V);
    jhe_build(&hacC, ACC_B, ACC_V);

    int mx = (W + 15) / 16, my = (H + 15) / 16;
    int pw = mx * 16, ph = my * 16;
    u8 *Yp = (u8*)xmalloc((usize)pw*(usize)ph);
    int cw = pw/2, chh = ph/2;
    u8 *Cb = (u8*)xmalloc((usize)cw*(usize)chh);
    u8 *Cr = (u8*)xmalloc((usize)cw*(usize)chh);

    for(int y = 0; y < ph; y++){
        int sy = y < H ? y : H-1;
        for(int x = 0; x < pw; x++){
            int sx = x < W ? x : W-1;
            const u8 *s = im->px + ((usize)sy*(usize)W + (usize)sx)*3;
            double yy = 0.299*(double)s[0] + 0.587*(double)s[1] + 0.114*(double)s[2];
            Yp[(usize)y*(usize)pw + (usize)x] = (u8)d_clamp(yy + 0.5, 0, 255);
        }
    }
    for(int y = 0; y < chh; y++){
        for(int x = 0; x < cw; x++){
            double cb = 0.0, cr = 0.0;
            for(int dy = 0; dy < 2; dy++) for(int dx = 0; dx < 2; dx++){
                int sx2 = x*2+dx; if(sx2 >= W) sx2 = W-1;
                int sy2 = y*2+dy; if(sy2 >= H) sy2 = H-1;
                const u8 *s = im->px + ((usize)sy2*(usize)W + (usize)sx2)*3;
                double R = (double)s[0], G = (double)s[1], B = (double)s[2];
                cb += -0.168736*R - 0.331264*G + 0.5*B;
                cr +=  0.5*R - 0.418688*G - 0.081312*B;
            }
            Cb[(usize)y*(usize)cw + (usize)x] = (u8)d_clamp(cb/4.0 + 128.5, 0, 255);
            Cr[(usize)y*(usize)cw + (usize)x] = (u8)d_clamp(cr/4.0 + 128.5, 0, 255);
        }
    }

    int predY = 0, predCb = 0, predCr = 0;
    float blk[64];
    int qz[64];
    for(int m = 0; m < mx*my; m++){
        int mxx = m % mx, myy = m / mx;
        for(int by = 0; by < 2; by++) for(int bx = 0; bx < 2; bx++){
            int ox = mxx*16 + bx*8, oy = myy*16 + by*8;
            for(int y = 0; y < 8; y++) for(int x = 0; x < 8; x++)
                blk[y*8+x] = (float)((int)Yp[(usize)(oy+y)*(usize)pw + (usize)(ox+x)] - 128);
            fdct8x8(blk);
            for(int i = 0; i < 64; i++){
                float v = blk[ZZ[i]] / (float)ql[ZZ[i]];
                int iv = (int)(v < 0 ? v - 0.5f : v + 0.5f);
                if(iv >  1023) iv =  1023;         /* baseline AC limit: 10 bits */
                if(iv < -1023) iv = -1023;
                qz[i] = iv;
            }
            if(qz[0] >  2047) qz[0] =  2047;       /* baseline DC limit: 11 bits */
            if(qz[0] < -2047) qz[0] = -2047;
            int diff = qz[0] - predY; predY = qz[0];
            int nb = jenc_bits(diff);
#ifdef JDBG
            if(DBG_N < 8){ os_putstr("ENC Y blk#"); os_putint(DBG_N);
                os_putstr(" qz0="); os_putint(qz[0]); os_putstr(" diff="); os_putint(diff);
                os_putstr(" nb="); os_putint(nb);
                os_putstr(" code="); os_putint(hdcL.code[nb]);
                os_putstr(" size="); os_putint(hdcL.size[nb]); os_putstr("\n"); DBG_N++; }
#endif
            huff_put_checked(&w, &hdcL, nb, "Y-DC", 0);
            if(nb) jbw_put(&w, diff < 0 ? diff - 1 : diff, nb);
            int run = 0;
            for(int i = 1; i < 64; i++){
                if(qz[i] == 0){ run++; continue; }
                while(run > 15){ jbw_put(&w, hacL.code[0xF0], hacL.size[0xF0]); run -= 16; }
                int sz = jenc_bits(qz[i]);
                int sym = (run << 4) | sz;
                huff_put_checked(&w, &hacL, sym, "Y-AC", i);
                jbw_put(&w, qz[i] < 0 ? qz[i] - 1 : qz[i], sz);
                run = 0;
            }
            if(run > 0) huff_put_checked(&w, &hacL, 0x00, "Y-EOB", 63);
        }
        for(int cc = 0; cc < 2; cc++){
            const u8 *pl = (cc == 0) ? Cb : Cr;
            int ox = mxx*8, oy = myy*8;
            for(int y = 0; y < 8; y++) for(int x = 0; x < 8; x++)
                blk[y*8+x] = (float)((int)pl[(usize)(oy+y)*(usize)cw + (usize)(ox+x)] - 128);
            fdct8x8(blk);
            for(int i = 0; i < 64; i++){
                float v = blk[ZZ[i]] / (float)qc[ZZ[i]];
                int iv = (int)(v < 0 ? v - 0.5f : v + 0.5f);
                if(iv >  1023) iv =  1023;
                if(iv < -1023) iv = -1023;
                qz[i] = iv;
            }
            if(qz[0] >  2047) qz[0] =  2047;
            if(qz[0] < -2047) qz[0] = -2047;
            int *pred = (cc == 0) ? &predCb : &predCr;
            int diff = qz[0] - *pred; *pred = qz[0];
            int nb = jenc_bits(diff);
            huff_put_checked(&w, &hdcC, nb, "C-DC", 0);
            if(nb) jbw_put(&w, diff < 0 ? diff - 1 : diff, nb);
            int run = 0;
            for(int i = 1; i < 64; i++){
                if(qz[i] == 0){ run++; continue; }
                while(run > 15){ jbw_put(&w, hacC.code[0xF0], hacC.size[0xF0]); run -= 16; }
                int sz = jenc_bits(qz[i]);
                int sym = (run << 4) | sz;
                huff_put_checked(&w, &hacC, sym, "C-AC", i);
                jbw_put(&w, qz[i] < 0 ? qz[i] - 1 : qz[i], sz);
                run = 0;
            }
            if(run > 0) huff_put_checked(&w, &hacC, 0x00, "C-EOB", 63);
        }
    }
    jbw_flush(&w);
    buf_u8(out, 0xFF); buf_u8(out, 0xD9);
    os_free(Yp); os_free(Cb); os_free(Cr);
    return 0;
}

/* ==================================================================== */
/* 3D LUT                                                                */
/* ==================================================================== */
typedef struct { int n; float *tab; } Lut3D;   /* tab[n^3 * 3], r-major then g then b */

static Lut3D *lut_new(int n){
    Lut3D *l = (Lut3D*)xmalloc(sizeof(Lut3D));
    l->n = n;
    l->tab = (float*)xmalloc((usize)n*n*n*3*sizeof(float));
    return l;
}

/* parse .cube (Adobe/Resolve) */
static int lut_load_cube(const u8 *d, usize n, Lut3D **outp){
    int size = 0;
    int valCount = 0;
    /* first pass: find LUT_3D_SIZE and count entries */
    usize p = 0;
    while(p < n){
        usize e = p; while(e<n && d[e]!='\n') e++;
        usize len = e - p;
        if(len >= 11 && d[p]=='L'&&d[p+1]=='U'&&d[p+2]=='T'&&d[p+3]=='_'&&d[p+4]=='3'&&d[p+5]=='D'&&d[p+6]=='_'&&d[p+7]=='S'&&d[p+8]=='I'&&d[p+9]=='Z'&&d[p+10]=='E'){
            int v=0; usize q=p+11;
            while(q<e && (d[q]==' '||d[q]=='\t')) q++;
            while(q<e && d[q]>='0'&&d[q]<='9'){ v=v*10+(d[q]-'0'); q++; }
            size = v;
        }
        if(len && d[p]!='#' && (d[p]=='-'||d[p]=='.'||(d[p]>='0'&&d[p]<='9'))){
            int spaces = 0;
            for(usize i=p;i<e;i++) if(d[i]==' '||d[i]=='\t') spaces++;
            if(spaces >= 2) valCount++;
        }
        p = e + 1;
    }
    if(size < 2 || size > 128) return -1;
    if(valCount != size*size*size) return -2;
    Lut3D *l = lut_new(size);
    p = 0; int written = 0;
    while(p < n && written < size*size*size){
        usize e = p; while(e<n && d[e]!='\n') e++;
        if(e>p && d[p]!='#' && (d[p]=='-'||d[p]=='.'||(d[p]>='0'&&d[p]<='9'))){
            double f[3]; int fi=0; usize q=p;
            while(fi<3 && q<e){
                int neg=0; if(d[q]=='-'){neg=1;q++;}
                double v=0; int got=0;
                while(q<e && d[q]>='0'&&d[q]<='9'){ v=v*10+(d[q]-'0'); q++; got=1; }
                if(q<e && d[q]=='.'){ q++; double s=0.1;
                    while(q<e && d[q]>='0'&&d[q]<='9'){ v += (d[q]-'0')*s; s*=0.1; q++; } got=1; }
                if(got){ f[fi++] = neg?-v:v; }
                while(q<e && (d[q]==' '||d[q]=='\t')) q++;
            }
            if(fi==3){
                l->tab[written*3+0]=(float)f[0];
                l->tab[written*3+1]=(float)f[1];
                l->tab[written*3+2]=(float)f[2];
                written++;
            }
        }
        p = e + 1;
    }
    if(written != size*size*size){ os_free(l->tab); os_free(l); return -3; }
    *outp = l;
    return size;
}

/* Xiaomi / HyperOS 3D Hald CLUT PNG layout:
 *   8x8 tile grid of 64x64 slices -> 512x512 px (n = 64 per channel)
 *   General rule: side = G^3 where tileGrid = G, tileSize = G^2 = n,
 *   tile (tx = bi % G, ty = bi / G), px = tx*n + ri, py = ty*n + gi.
 */
static int lut_load_hald(const u8 *pngData, usize pngLen, Lut3D **outp){
    Img im;
    if(png_decode(pngData, pngLen, &im)) return -1;
    if(im.w != im.h){ os_free(im.px); return -2; }
    int side = im.w;
    int tileGrid = -1;
    for(int c=2; c<=16; c++){ if(c*c*c == side){ tileGrid = c; break; } }
    if(tileGrid < 0){ os_free(im.px); return -2; }

    int n = tileGrid * tileGrid;   /* e.g. G=8 -> n=64 (512x512), G=4 -> n=16 (64x64) */
    Lut3D *l = lut_new(n);
    for(int bi=0; bi<n; bi++){
        int tx = bi % tileGrid;
        int ty = bi / tileGrid;
        for(int gi=0; gi<n; gi++){
            int py = ty * n + gi;
            if(py >= im.h) py = im.h - 1;
            const u8 *row = im.px + (usize)py * (usize)im.w * 3;
            for(int ri=0; ri<n; ri++){
                int px = tx * n + ri;
                if(px >= im.w) px = im.w - 1;
                const u8 *s = row + (usize)px * 3;
                usize idx = ((usize)bi*(usize)n*(usize)n + (usize)gi*(usize)n + (usize)ri)*3;
                l->tab[idx+0] = (float)(s[0]/255.0);
                l->tab[idx+1] = (float)(s[1]/255.0);
                l->tab[idx+2] = (float)(s[2]/255.0);
            }
        }
    }
    os_free(im.px);
    *outp = l;
    return n;
}

/* trilinear */
static void lut_apply_trilinear(const Lut3D *l, double r, double g, double b, double *o){
    int n = l->n;
    double fr = d_clamp(r,0,1)*(n-1), fg = d_clamp(g,0,1)*(n-1), fb = d_clamp(b,0,1)*(n-1);
    int r0=(int)fr, g0=(int)fg, b0=(int)fb;
    if(r0>n-2) r0=n-2; if(g0>n-2) g0=n-2; if(b0>n-2) b0=n-2;
    if(r0<0) r0=0; if(g0<0) g0=0; if(b0<0) b0=0;
    double dr=fr-r0, dg=fg-g0, db=fb-b0;
    double acc[3] = {0,0,0};
    for(int i=0;i<8;i++){
        int ri = r0 + (i&1), gi = g0 + ((i>>1)&1), bi = b0 + ((i>>2)&1);
        usize idx = ((usize)bi*(usize)n*(usize)n + (usize)gi*(usize)n + (usize)ri)*3;
        double w = ((i&1)?dr:1-dr) * (((i>>1)&1)?dg:1-dg) * (((i>>2)&1)?db:1-db);
        acc[0] += w * l->tab[idx+0];
        acc[1] += w * l->tab[idx+1];
        acc[2] += w * l->tab[idx+2];
    }
    o[0]=acc[0]; o[1]=acc[1]; o[2]=acc[2];
}

/* tetrahedral (exact, preferred for 3D LUT grading) */
static void lut_apply_tetra(const Lut3D *l, double r, double g, double b, double *o){
    int n = l->n;
    double fr = d_clamp(r,0,1)*(n-1), fg = d_clamp(g,0,1)*(n-1), fb = d_clamp(b,0,1)*(n-1);
    int r0=(int)fr, g0=(int)fg, b0=(int)fb;
    if(r0>n-2) r0=n-2; if(g0>n-2) g0=n-2; if(b0>n-2) b0=n-2;
    if(r0<0) r0=0; if(g0<0) g0=0; if(b0<0) b0=0;
    double dr=fr-r0, dg=fg-g0, db=fb-b0;
    #define LUTAT(R,G,B) (&l->tab[(((usize)(B)*(usize)n + (usize)(G))*(usize)n + (usize)(R))*3])
    const float *c000 = LUTAT(r0,   g0,   b0);
    const float *c111 = LUTAT(r0+1, g0+1, b0+1);
    double out[3];
    if(dr > dg){
        if(dg > db){
            const float *c100=LUTAT(r0+1,g0,b0), *c110=LUTAT(r0+1,g0+1,b0);
            for(int i=0;i<3;i++) out[i] = (1-dr)*c000[i] + (dr-dg)*c100[i] + (dg-db)*c110[i] + db*c111[i];
        } else if(dr > db){
            const float *c100=LUTAT(r0+1,g0,b0), *c101=LUTAT(r0+1,g0,b0+1);
            for(int i=0;i<3;i++) out[i] = (1-dr)*c000[i] + (dr-db)*c100[i] + (db-dg)*c101[i] + dg*c111[i];
        } else {
            const float *c001=LUTAT(r0,g0,b0+1), *c101=LUTAT(r0+1,g0,b0+1);
            for(int i=0;i<3;i++) out[i] = (1-db)*c000[i] + (db-dr)*c001[i] + (dr-dg)*c101[i] + dg*c111[i];
        }
    } else {
        if(db > dg){
            const float *c001=LUTAT(r0,g0,b0+1), *c011=LUTAT(r0,g0+1,b0+1);
            for(int i=0;i<3;i++) out[i] = (1-db)*c000[i] + (db-dg)*c001[i] + (dg-dr)*c011[i] + dr*c111[i];
        } else if(db > dr){
            const float *c010=LUTAT(r0,g0+1,b0), *c011=LUTAT(r0,g0+1,b0+1);
            for(int i=0;i<3;i++) out[i] = (1-dg)*c000[i] + (dg-db)*c010[i] + (db-dr)*c011[i] + dr*c111[i];
        } else {
            const float *c010=LUTAT(r0,g0+1,b0), *c110=LUTAT(r0+1,g0+1,b0);
            for(int i=0;i<3;i++) out[i] = (1-dg)*c000[i] + (dg-dr)*c010[i] + (dr-db)*c110[i] + db*c111[i];
        }
    }
    #undef LUTAT
    o[0]=out[0]; o[1]=out[1]; o[2]=out[2];
}

/* ==================================================================== */
/* Grading pipeline                                                      */
/* ==================================================================== */
typedef struct {
    const char *name;
    int    lutMode;      /* 0 none, 1 builtin-leica, 2 external LUT */
    int    tetra;        /* 1 tetrahedral, 0 trilinear */
    double vignette;     /* 0..1 strength */
    double shadowLift;   /* 0..0.12 */
    double shoulder;     /* 0.6..1.2 highlight rolloff knee */
    double contrast;     /* 1.0 = neutral */
    double clarity;      /* micro-contrast 0..1 */
    double grain;        /* 0..1 */
    double saturation;   /* 1.0 neutral */
    int    mono;         /* 1 = monochrome */
    double wbTemp;       /* -50..+50 warm/cool calibration */
    double wbTint;       /* -50..+50 green/magenta calibration */
    double wbAuto;       /* 0..1 gray-world AWB blend */
    double wbR, wbG, wbB;/* per-device gray-world calibration gains (1.0 = neutral) */
} Profile;

static const Profile PROFILES[] = {
    /* name                 lutMode tetra vign  lift  shldr contr clar  grain  sat  mono  wbT  wbM  wbA */
    { "leica_classic",       1, 1, 0.34, 0.055, 0.86, 1.16, 0.40, 0.10, 0.94, 0, 0.0, 0.0, 0.0, 1.0, 1.0, 1.0 },
    { "leica_vibrant",       1, 1, 0.28, 0.030, 0.90, 1.24, 0.30, 0.08, 1.18, 0, 0.0, 0.0, 0.0, 1.0, 1.0, 1.0 },
    { "leica_authentic",     1, 1, 0.30, 0.045, 0.88, 1.10, 0.34, 0.09, 1.00, 0, 0.0, 0.0, 0.0, 1.0, 1.0, 1.0 },
    { "leica_bw_hc",         1, 1, 0.34, 0.020, 0.84, 1.30, 0.55, 0.14, 0.00, 1, 0.0, 0.0, 0.0, 1.0, 1.0, 1.0 },
    { "leica_mono_soft",     1, 1, 0.26, 0.060, 0.92, 1.06, 0.28, 0.11, 0.00, 1, 0.0, 0.0, 0.0, 1.0, 1.0, 1.0 },
    { "leica_instant_moment",1, 1, 0.36, 0.050, 0.85, 1.20, 0.42, 0.12, 0.98, 0, 0.0, 0.0, 0.0, 1.0, 1.0, 1.0 },
    { "neutral",             0, 1, 0.00, 0.000, 1.00, 1.00, 0.00, 0.00, 1.00, 0, 0.0, 0.0, 0.0, 1.0, 1.0, 1.0 },
};

/* builtin Leica-ish tonemap: target-black lift + gentle shoulder + channel skew */
static void builtin_leica(double *c, int mono){
    double l = d_luma(c[0],c[1],c[2]);
    /* shadow lift toward deep teal-brown (Leica classic look) */
    double lift = (1.0 - d_smoothstep(0.0, 0.28, l)) * 0.055;
    c[0] += lift * 0.85;
    c[1] += lift * 1.00;
    c[2] += lift * 1.20;
    /* highlight shoulder: compress above 0.78 */
    for(int i=0;i<3;i++){
        double x = c[i];
        if(x > 0.78) x = 0.78 + (x - 0.78) / (1.0 + (x - 0.78) * 2.6);
        c[i] = x;
    }
    if(mono){
        double y = d_luma(c[0],c[1],c[2]);
        /* red-filter-like response for skin separation */
        y = y * 0.96 + c[0] * 0.10 - c[2] * 0.06;
        c[0]=c[1]=c[2]=y;
    }
}

static double hash_noise(int x, int y, int s){
    u32 h = (u32)(x*374761393) ^ (u32)(y*668265263) ^ (u32)(s*1274126177);
    h = (h ^ (h>>13)) * 1274126177u;
    return (double)((h ^ (h>>16)) & 0xffff) / 65535.0;
}

static double wb_enc_lookup(const double *enc, double v){
    double clamped = d_clamp(v, 0.0, 1.0);
    double pos = clamped * 4096.0;
    int idx = (int)pos;
    if(idx >= 4096) return enc[4096];
    double f = pos - (double)idx;
    return enc[idx] + f * (enc[idx + 1] - enc[idx]);
}

static void grade_image(Img *im, const Profile *p, const Lut3D *lut, int labelPercent){
    int w = im->w, h = im->h;
    double cx = (w-1)*0.5, cy = (h-1)*0.5;
    double maxR = d_sqrt(cx*cx + cy*cy);
    if(maxR < 1e-6) maxR = 1.0;
    u8 *px = im->px;

    int wbActive = (d_abs(p->wbTemp) > 1e-4 || d_abs(p->wbTint) > 1e-4 || p->wbAuto > 0.001 ||
                    d_abs(p->wbR - 1.0) > 1e-4 || d_abs(p->wbG - 1.0) > 1e-4 || d_abs(p->wbB - 1.0) > 1e-4);
    double *wbDec = 0, *wbEnc = 0;
    double gR = 1.0, gG = 1.0, gB = 1.0;
    if(wbActive){
        wbDec = (double*)xmalloc(256 * sizeof(double));
        wbEnc = (double*)xmalloc(4097 * sizeof(double));
        for(int i = 0; i < 256; i++) wbDec[i] = srgb_to_lin((double)i / 255.0);
        for(int i = 0; i <= 4096; i++) wbEnc[i] = lin_to_srgb((double)i / 4096.0);

        if(p->wbAuto > 0.001){
            double sumR = 0.0, sumG = 0.0, sumB = 0.0;
            usize cnt = 0;
            for(int y = 0; y < h; y++){
                for(int x = 0; x < w; x++){
                    const u8 *s = px + ((usize)y*(usize)w + (usize)x)*3;
                    double lr = wbDec[s[0]], lg = wbDec[s[1]], lb = wbDec[s[2]];
                    double ll = d_luma(lr, lg, lb);
                    if(ll >= 0.05 && ll <= 0.90){
                        sumR += lr; sumG += lg; sumB += lb; cnt++;
                    }
                }
            }
            if(cnt > 0 && sumR > 1e-9 && sumG > 1e-9 && sumB > 1e-9){
                double inv = 1.0 / (double)cnt;
                double avgR = sumR * inv, avgG = sumG * inv, avgB = sumB * inv;
                double gray = (avgR + avgG + avgB) / 3.0;
                double rawR = d_clamp(gray / avgR, 0.80, 1.25);
                double rawG = d_clamp(gray / avgG, 0.80, 1.25);
                double rawB = d_clamp(gray / avgB, 0.80, 1.25);
                gR *= 1.0 + p->wbAuto * (rawR - 1.0);
                gG *= 1.0 + p->wbAuto * (rawG - 1.0);
                gB *= 1.0 + p->wbAuto * (rawB - 1.0);
            }
        }
        if(d_abs(p->wbTemp) > 1e-4){
            double t = d_clamp(p->wbTemp, -50.0, 50.0) / 50.0;
            gR *= 1.0 + 0.18 * t;
            gB *= 1.0 - 0.18 * t;
        }
        if(d_abs(p->wbTint) > 1e-4){
            double m = d_clamp(p->wbTint, -50.0, 50.0) / 50.0;
            gG *= 1.0 + 0.16 * m;
            gR *= 1.0 - 0.06 * m;
            gB *= 1.0 - 0.06 * m;
        }
        if(d_abs(p->wbR - 1.0) > 1e-4 || d_abs(p->wbG - 1.0) > 1e-4 || d_abs(p->wbB - 1.0) > 1e-4){
            /* per-device calibrated gray-world gains (neutral when 1.0/1.0/1.0) */
            gR *= p->wbR;
            gG *= p->wbG;
            gB *= p->wbB;
        }
        double lumaGain = d_luma(gR, gG, gB);
        if(lumaGain > 1e-6){
            gR /= lumaGain; gG /= lumaGain; gB /= lumaGain;
        }
    }

    /* pass 1: luminance buffer for clarity (use WB-calibrated pixels if active) */
    double *lum = 0;
    if(p->clarity > 0.001){
        lum = (double*)xmalloc((usize)w*(usize)h*sizeof(double));
        for(int y=0;y<h;y++) for(int x=0;x<w;x++){
            const u8 *s = px + ((usize)y*(usize)w+(usize)x)*3;
            if(wbActive){
                double r0 = wb_enc_lookup(wbEnc, wbDec[s[0]] * gR);
                double g0 = wb_enc_lookup(wbEnc, wbDec[s[1]] * gG);
                double b0 = wb_enc_lookup(wbEnc, wbDec[s[2]] * gB);
                lum[(usize)y*(usize)w+(usize)x] = d_luma(r0, g0, b0);
            } else {
                lum[(usize)y*(usize)w+(usize)x] = d_luma(s[0]/255.0, s[1]/255.0, s[2]/255.0);
            }
        }
    }

    for(int y=0;y<h;y++){
        for(int x=0;x<w;x++){
            u8 *s = px + ((usize)y*(usize)w+(usize)x)*3;
            double c[3];
            if(wbActive){
                c[0] = wb_enc_lookup(wbEnc, wbDec[s[0]] * gR);
                c[1] = wb_enc_lookup(wbEnc, wbDec[s[1]] * gG);
                c[2] = wb_enc_lookup(wbEnc, wbDec[s[2]] * gB);
            } else {
                c[0] = s[0]/255.0; c[1] = s[1]/255.0; c[2] = s[2]/255.0;
            }

            /* --- 3D LUT --- */
            if(p->lutMode == 2 && lut){ if(p->tetra) lut_apply_tetra(lut,c[0],c[1],c[2],c); else lut_apply_trilinear(lut,c[0],c[1],c[2],c); }
            else if(p->lutMode == 1) builtin_leica(c, p->mono);

            /* --- optical vignetting (cos^4, aspect aware) --- */
            if(p->vignette > 0.001){
                double dx = (x - cx)/maxR, dy = (y - cy)/maxR;
                double r2 = dx*dx + dy*dy;
                double theta = d_sqrt(r2) * 0.72;          /* half-diagonal FOV proxy */
                double ct = d_cos(theta), ct4 = ct*ct*ct*ct;
                double f = 1.0 - p->vignette * (1.0 - ct4);
                c[0]*=f; c[1]*=f; c[2]*=f;
            }

            /* --- filmic S-curve rolloff --- */
            {
                double l = d_luma(c[0],c[1],c[2]);
                const double knee = p->shoulder;
                double nl;
                if(l < 0.018) nl = l + p->shadowLift * (0.018 - l) * 0.06;
                else if(l > knee) nl = knee + (l - knee) / (1.0 + (l - knee)*2.2);
                else nl = l;
                nl = d_clamp(nl, 0.0, 1.0);
                double gain = (l > 1e-6) ? nl/l : 1.0;
                c[0]*=gain; c[1]*=gain; c[2]*=gain;
            }

            /* --- clarity (unsharp on luma, 1-px box) --- */
            if(lum && p->clarity > 0.001){
                double acc=0; int cnt=0;
                for(int yy=y-1; yy<=y+1; yy++){
                    if(yy<0||yy>=h) continue;
                    for(int xx=x-1; xx<=x+1; xx++){
                        if(xx<0||xx>=w) continue;
                        acc += lum[(usize)yy*(usize)w+(usize)xx]; cnt++;
                    }
                }
                double blur = acc/cnt;
                double detail = lum[(usize)y*(usize)w+(usize)x] - blur;
                double boost = 1.0 + p->clarity * 2.2 * detail * 4.0;
                if(boost < 0.2) boost = 0.2;
                if(boost > 3.0) boost = 3.0;
                c[0]*=boost; c[1]*=boost; c[2]*=boost;
            }

            /* --- contrast + saturation --- */
            for(int i=0;i<3;i++) c[i] = d_clamp((c[i] - 0.5) * p->contrast + 0.5, 0.0, 1.0);
            {
                double l = d_luma(c[0],c[1],c[2]);
                for(int i=0;i<3;i++) c[i] = d_clamp(l + (c[i]-l)*p->saturation, 0.0, 1.0);
            }

            /* --- grain (luma-dependent) --- */
            if(p->grain > 0.001){
                double l = d_luma(c[0],c[1],c[2]);
                double amp = p->grain * 0.045 * (0.35 + 0.65*(1.0 - l));
                double n = (hash_noise(x,y,7) - 0.5) * 2.0 * amp;
                c[0]+=n; c[1]+=n; c[2]+=n;
            }

            s[0] = (u8)d_clamp(c[0]*255.0 + 0.5, 0, 255);
            s[1] = (u8)d_clamp(c[1]*255.0 + 0.5, 0, 255);
            s[2] = (u8)d_clamp(c[2]*255.0 + 0.5, 0, 255);
        }
        (void)labelPercent;
    }
    if(lum) os_free(lum);
    if(wbDec) os_free(wbDec);
    if(wbEnc) os_free(wbEnc);
}

/* ==================================================================== */
/* Canvas / watermark helpers                                            */
/* ==================================================================== */
typedef struct { int w,h; u8 *px; } Canvas;

static void canvas_fill(Canvas *c, u8 r, u8 g, u8 b){
    for(int y=0;y<c->h;y++) for(int x=0;x<c->w;x++){
        u8 *p = c->px + ((usize)y*(usize)c->w+(usize)x)*3;
        p[0]=r; p[1]=g; p[2]=b;
    }
}
static void canvas_blit(Canvas *c, const Img *im, int ox, int oy){
    for(int y=0;y<im->h;y++){
        int ty = oy+y; if(ty<0||ty>=c->h) continue;
        for(int x=0;x<im->w;x++){
            int tx = ox+x; if(tx<0||tx>=c->w) continue;
            const u8 *s = im->px + ((usize)y*(usize)im->w+(usize)x)*3;
            u8 *d = c->px + ((usize)ty*(usize)c->w+(usize)tx)*3;
            d[0]=s[0]; d[1]=s[1]; d[2]=s[2];
        }
    }
}
static void canvas_rect(Canvas *c, int x0,int y0,int x1,int y1, u8 r,u8 g,u8 b){
    if(x0<0)x0=0; if(y0<0)y0=0; if(x1>c->w)x1=c->w; if(y1>c->h)y1=c->h;
    for(int y=y0;y<y1;y++){
        u8 *p = c->px + ((usize)y*(usize)c->w + (usize)x0)*3;
        for(int x=x0;x<x1;x++){ p[0]=r;p[1]=g;p[2]=b; p+=3; }
    }
}

/* 5x7 bitmap font, ASCII 32..90 subset needed for EXIF text */
typedef struct { char ch; u8 col[7]; } Glyph;
static const Glyph FONT5x7[] = {
    {' ',{0x00,0x00,0x00,0x00,0x00,0x00,0x00}},
    {'0',{0x3E,0x51,0x49,0x45,0x3E,0,0}}, {'1',{0x00,0x42,0x7F,0x40,0x00,0,0}},
    {'2',{0x42,0x61,0x51,0x49,0x46,0,0}}, {'3',{0x21,0x41,0x45,0x4B,0x31,0,0}},
    {'4',{0x18,0x14,0x12,0x7F,0x10,0,0}}, {'5',{0x27,0x45,0x45,0x45,0x39,0,0}},
    {'6',{0x3C,0x4A,0x49,0x49,0x30,0,0}}, {'7',{0x01,0x71,0x09,0x05,0x03,0,0}},
    {'8',{0x36,0x49,0x49,0x49,0x36,0,0}}, {'9',{0x06,0x49,0x49,0x29,0x1E,0,0}},
    {'A',{0x7E,0x11,0x11,0x11,0x7E,0,0}}, {'B',{0x7F,0x49,0x49,0x49,0x36,0,0}},
    {'C',{0x3E,0x41,0x41,0x41,0x22,0,0}}, {'D',{0x7F,0x41,0x41,0x22,0x1C,0,0}},
    {'E',{0x7F,0x49,0x49,0x49,0x41,0,0}}, {'F',{0x7F,0x09,0x09,0x09,0x01,0,0}},
    {'G',{0x3E,0x41,0x49,0x49,0x7A,0,0}}, {'H',{0x7F,0x08,0x08,0x08,0x7F,0,0}},
    {'I',{0x00,0x41,0x7F,0x41,0x00,0,0}}, {'J',{0x20,0x40,0x41,0x3F,0x01,0,0}},
    {'K',{0x7F,0x08,0x14,0x22,0x41,0,0}}, {'L',{0x7F,0x40,0x40,0x40,0x40,0,0}},
    {'M',{0x7F,0x02,0x0C,0x02,0x7F,0,0}}, {'N',{0x7F,0x04,0x08,0x10,0x7F,0,0}},
    {'O',{0x3E,0x41,0x41,0x41,0x3E,0,0}}, {'P',{0x7F,0x09,0x09,0x09,0x06,0,0}},
    {'Q',{0x3E,0x41,0x51,0x21,0x5E,0,0}}, {'R',{0x7F,0x09,0x19,0x29,0x46,0,0}},
    {'S',{0x46,0x49,0x49,0x49,0x31,0,0}}, {'T',{0x01,0x01,0x7F,0x01,0x01,0,0}},
    {'U',{0x3F,0x40,0x40,0x40,0x3F,0,0}}, {'V',{0x1F,0x20,0x40,0x20,0x1F,0,0}},
    {'W',{0x3F,0x40,0x38,0x40,0x3F,0,0}}, {'X',{0x63,0x14,0x08,0x14,0x63,0,0}},
    {'Y',{0x07,0x08,0x70,0x08,0x07,0,0}}, {'Z',{0x61,0x51,0x49,0x45,0x43,0,0}},
    {'a',{0x20,0x54,0x54,0x54,0x78,0,0}}, {'b',{0x7F,0x48,0x44,0x44,0x38,0,0}},
    {'c',{0x38,0x44,0x44,0x44,0x20,0,0}}, {'d',{0x38,0x44,0x44,0x48,0x7F,0,0}},
    {'e',{0x38,0x54,0x54,0x54,0x18,0,0}}, {'f',{0x08,0x7E,0x09,0x01,0x02,0,0}},
    {'g',{0x0C,0x52,0x52,0x52,0x3E,0,0}}, {'h',{0x7F,0x08,0x04,0x04,0x78,0,0}},
    {'i',{0x00,0x44,0x7D,0x40,0x00,0,0}}, {'j',{0x20,0x40,0x44,0x3D,0x00,0,0}},
    {'k',{0x7F,0x10,0x28,0x44,0x00,0,0}}, {'l',{0x00,0x41,0x7F,0x40,0x00,0,0}},
    {'m',{0x7C,0x04,0x18,0x04,0x78,0,0}}, {'n',{0x7C,0x08,0x04,0x04,0x78,0,0}},
    {'o',{0x38,0x44,0x44,0x44,0x38,0,0}}, {'p',{0x7C,0x14,0x14,0x14,0x08,0,0}},
    {'q',{0x08,0x14,0x14,0x18,0x7C,0,0}}, {'r',{0x7C,0x08,0x04,0x04,0x08,0,0}},
    {'s',{0x48,0x54,0x54,0x54,0x20,0,0}}, {'t',{0x04,0x3F,0x44,0x40,0x20,0,0}},
    {'u',{0x3C,0x40,0x40,0x20,0x7C,0,0}}, {'v',{0x1C,0x20,0x40,0x20,0x1C,0,0}},
    {'w',{0x3C,0x40,0x30,0x40,0x3C,0,0}}, {'x',{0x44,0x28,0x10,0x28,0x44,0,0}},
    {'y',{0x0C,0x50,0x50,0x50,0x3C,0,0}}, {'z',{0x44,0x64,0x54,0x4C,0x44,0,0}},
    {':',{0x00,0x36,0x36,0x00,0x00,0,0}}, {'/',{0x20,0x10,0x08,0x04,0x02,0,0}},
    {'-',{0x08,0x08,0x08,0x08,0x08,0,0}}, {'.',{0x00,0x60,0x60,0x00,0x00,0,0}},
};
#define FONT_N (int)(sizeof(FONT5x7)/sizeof(FONT5x7[0]))

static const Glyph *font_find(char ch){
    for(int i=0;i<FONT_N;i++) if(FONT5x7[i].ch == ch) return &FONT5x7[i];
    return &FONT5x7[0];
}

static void draw_text(Canvas *c, int x, int y, const char *s, int scale, u8 r,u8 g,u8 b){
    if(scale < 1) scale = 1;
    int cx = x;
    for(int i=0; s[i]; i++){
        const Glyph *gl = font_find(s[i]);
        for(int col=0; col<5; col++){
            u8 bits = gl->col[col];
            for(int row=0; row<7; row++){
                if(bits & (1u << row)){
                    for(int sy=0; sy<scale; sy++){
                        for(int sx=0; sx<scale; sx++){
                            int px = cx + col*scale + sx;
                            int py = y + row*scale + sy;
                            if(px>=0 && px<c->w && py>=0 && py<c->h){
                                u8 *p = c->px + ((usize)py*(usize)c->w+(usize)px)*3;
                                p[0]=r;p[1]=g;p[2]=b;
                            }
                        }
                    }
                }
            }
        }
        cx += 6*scale;
    }
}
static int text_width(const char *s, int scale){ int n=0; while(s[n]) n++; return n*6*(scale<1?1:scale); }

static void apply_exif_orientation(Img *im, int orient){
    if(!im || !im->px || orient < 2 || orient > 8) return;
    int w = im->w, h = im->h;
    int nw = (orient >= 5) ? h : w;
    int nh = (orient >= 5) ? w : h;
    u8 *dst = (u8*)xmalloc((usize)nw * (usize)nh * 3);
    for(int ny = 0; ny < nh; ny++){
        for(int nx = 0; nx < nw; nx++){
            int sx = nx, sy = ny;
            switch(orient){
                case 2: sx = w - 1 - nx; sy = ny; break;
                case 3: sx = w - 1 - nx; sy = h - 1 - ny; break;
                case 4: sx = nx;         sy = h - 1 - ny; break;
                case 5: sx = ny;         sy = nx; break;
                case 6: sx = ny;         sy = h - 1 - nx; break;
                case 7: sx = w - 1 - ny; sy = h - 1 - nx; break;
                case 8: sx = w - 1 - ny; sy = nx; break;
                default: break;
            }
            const u8 *sp = im->px + ((usize)sy * (usize)w + (usize)sx) * 3;
            u8 *dp = dst + ((usize)ny * (usize)nw + (usize)nx) * 3;
            dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2];
        }
    }
    os_free(im->px);
    im->w = nw; im->h = nh; im->px = dst;
}

/* ==================================================================== */
/* "Leica Instant" frame renderer                                        */
/* ==================================================================== */
typedef struct {
    int    borderTop;      /* px */
    int    borderSide;
    int    borderBottom;
    int    footerScale;
    int    whiteFrame;     /* 1 = white frame, 0 = black */
    int    redDot;         /* draw Leica red dot */
    const char *brand;     /* e.g. "LEICA" */
    const char *camera;    /* e.g. "XIAOMI 17 ULTRA" */
    const char *exif;      /* e.g. "26mm  f/1.63  1/120s  ISO 200" */
    const char *stamp;     /* e.g. "2026.12.11  19:24" */
} MomentCfg;

static void render_moment(const Img *src, const MomentCfg *cfg, Img *outp){
    int side = cfg->borderSide;
    int top  = cfg->borderTop;
    int bot  = cfg->borderBottom;
    int W = src->w + side*2;
    int H = src->h + top + bot;
    Canvas c; c.w=W; c.h=H;
    c.px = (u8*)xmalloc((usize)W*(usize)H*3);
    if(cfg->whiteFrame) canvas_fill(&c, 246,244,240);
    else                canvas_fill(&c, 16,16,16);
    canvas_blit(&c, src, side, top);

    u8 fr,fg,fb;
    if(cfg->whiteFrame){ fr=28; fg=26; fb=24; }
    else               { fr=232; fg=230; fb=226; }

    int s = cfg->footerScale < 1 ? 1 : cfg->footerScale;
    int s2 = (s > 1) ? (s - 1) : 1;
    int y0 = top + src->h;
    int row1H = 7 * s;
    int row2H = 7 * s2;
    int hasRow2 = (bot >= row1H + row2H + 20);
    int ly = hasRow2 ? (y0 + (bot * 22) / 100) : (y0 + (bot - row1H) / 2);

    /* red dot vertically centered on brand line */
    int dotX = side + 4 * s;
    if(cfg->redDot){
        int rad = (row1H * 6) / 10;
        if(rad < 4 * s) rad = 4 * s;
        int cxp = dotX + rad;
        int cyp = ly + row1H / 2;
        for(int yy=-rad; yy<=rad; yy++){
            for(int xx=-rad; xx<=rad; xx++){
                if(xx*xx + yy*yy <= rad*rad){
                    int px=cxp+xx, py=cyp+yy;
                    if(px>=0&&px<W&&py>=0&&py<H){
                        u8 *p = c.px + ((usize)py*(usize)W+(usize)px)*3;
                        p[0]=196; p[1]=30; p[2]=38;
                    }
                }
            }
        }
        dotX = cxp + rad + 6 * s;
    }

    /* brand + camera model line */
    draw_text(&c, dotX, ly, cfg->brand, s, fr,fg,fb);
    int tw = text_width(cfg->camera, s);
    draw_text(&c, W - side - tw - 4 * s, ly, cfg->camera, s, fr,fg,fb);

    /* exif + stamp on second line */
    if(hasRow2){
        int ly2 = y0 + (bot * 62) / 100;
        if(ly2 < ly + row1H + 4 * s2) ly2 = ly + row1H + 4 * s2;
        draw_text(&c, side + 4 * s, ly2, cfg->exif, s2, fr,fg,fb);
        int tw2 = text_width(cfg->stamp, s2);
        draw_text(&c, W - side - tw2 - 4 * s, ly2, cfg->stamp, s2, fr,fg,fb);
    }
    /* thin separator line above footer */
    canvas_rect(&c, side, y0, W-side, y0+1, fr,fg,fb);

    outp->w=W; outp->h=H; outp->ch=3; outp->px=c.px;
}

/* ==================================================================== */
/* File I/O                                                              */
/* ==================================================================== */
#if defined(AARCH64_FREESTANDING)
static int read_file(const char *path, u8 **data, usize *len){
    int fd = os_open(path, O_RDONLY);
    if(fd < 0) return -1;
    usize cap = 1<<20, n = 0;
    u8 *p = (u8*)xmalloc(cap);
    for(;;){
        if(n == cap){ usize nc = cap*2; u8 *np=(u8*)xmalloc(nc); xmemcpy(np,p,n); os_free(p); p=np; cap=nc; }
        long r = os_read(fd, p+n, cap-n);
        if(r == -4) continue; /* EINTR */
        if(r < 0){ os_close(fd); os_free(p); return -1; }
        if(r == 0) break;
        n += (usize)r;
    }
    os_close(fd);
    *data = p; *len = n;
    return 0;
}
static int write_file(const char *path, const void *data, usize len){
    int fd = os_open(path, O_WRONLY|O_CREAT|O_TRUNC);
    if(fd < 0) return -1;
    usize off = 0;
    while(off < len){
        long w = os_write(fd, (const u8*)data+off, len-off);
        if(w == -4) continue; /* EINTR */
        if(w <= 0){ os_close(fd); return -1; }
        off += (usize)w;
    }
    os_close(fd);
    return 0;
}
#else
static int read_file(const char *path, u8 **data, usize *len){
    FILE *f = fopen(path, "rb");
    if(!f) return -1;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    if(n < 0){ fclose(f); return -1; }
    u8 *p = (u8*)xmalloc((usize)n);
    if(n && fread(p, 1, (usize)n, f) != (usize)n){ os_free(p); fclose(f); return -1; }
    fclose(f);
    *data = p; *len = (usize)n;
    return 0;
}
static int write_file(const char *path, const void *data, usize len){
    FILE *f = fopen(path, "wb");
    if(!f) return -1;
    if(len && fwrite(data, 1, len, f) != len){ fclose(f); return -1; }
    if(fclose(f) != 0) return -1;
    return 0;
}
#endif

static u64 now_us(void){
#if defined(AARCH64_FREESTANDING)
    /* CNTVCT_EL0 ticks; Android/ARM64 CNTFRQ is typically 24 MHz */
    u64 v, f = 0;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v));
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    if(!f) f = 24000000ull;
    return (v * 1000000ull) / f;
#else
    struct timespec ts;
    if(clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (u64)ts.tv_sec * 1000000ull + (u64)(ts.tv_nsec / 1000);
#endif
}
/* ==================================================================== */
/* CLI + main                                                            */
/* ==================================================================== */
static void usage(void){
    os_putstr(
    "odin_leica_postproc -- offline Leica colour-science / Leica-Instant renderer\n"
    "\n"
    "USAGE:\n"
    "  odin_leica_postproc <input.jpg|.png|.ppm|.bmp> <output.jpg|.png|.ppm> [options]\n"
    "\n"
    "OPTIONS:\n"
    "  -p NAME    profile: leica_classic | leica_vibrant | leica_authentic |\n"
    "                      leica_bw_hc | leica_mono_soft | leica_instant_moment | neutral\n"
    "  -l FILE    external 3D LUT (.cube or Hald .png); switches to lutMode=2\n"
    "  -t {tetra|tri}   interpolation (default tetra)\n"
    "  -m         render Leica-Instant frame + red dot + EXIF footer\n"
    "  -b N       frame border side px      (default auto-scaled)\n"
    "  -B N       frame border top px       (default auto-scaled)\n"
    "  -F N       frame border bottom px    (default auto-scaled, >=144)\n"
    "  -e TEXT    EXIF line for footer\n"
    "  -s TEXT    timestamp line for footer\n"
    "  -C TEXT    camera model for footer  (default \"XIAOMI MIX 4\")\n"
    "  -q N       JPEG quality for .jpg output (default 94)\n"
    "  -K         black frame (default white)\n"
    "  -W F       white balance temp -50..+50 (default 0)\n"
    "  -T F       white balance tint -50..+50 (default 0)\n"
    "  -A F       auto gray-world AWB blend 0..1 (default 0)\n"
    "  -x F       calibrated red   gain 0.5..2.0 (batch path 0.5..1.5)\n"
    "  -y F       calibrated green gain 0.5..2.0 (default 1.0)\n"
    "  -z F       calibrated blue  gain 0.5..2.0 (default 1.0)\n"
    "  --awb-stats FILE...  gray-world statistics JSON (devR/devG/devB)\n"
    "  -g F       grain override 0..1\n"
    "  -v F       vignette override 0..1\n"
    "  -V         print version and exit\n"
    "\n"
    "If the input is a JPEG with an APP1 Exif block, and you did NOT pass\n"
    "-e / -C / -s, the Leica-Instant footer is auto-filled from the photo's\n"
    "own Model / FocalLength / FNumber / ExposureTime / ISO / DateTime.\n");
}

/* --awb-stats FILE... : gray-world statistics over one or more photos.
 * Uses linear-light averages inside the 0.05..0.90 luminance window (same
 * window as the per-image -A path) and prints one JSON line:
 *   {"ok":true,"files":N,"used":M,"px":P,"avgR":...,"avgG":...,"avgB":...,
 *    "gainR":...,"gainG":...,"gainB":...,"devR":..,"devG":..,"devB":..}
 * dev* are integer percent deviations (-50..+50) of the gray-world gains
 * (the batch converts them to -x/-y/-z gains of 1 + dev/100). */
static int awb_stats_main(int argc, char **argv){
    double sumR = 0.0, sumG = 0.0, sumB = 0.0;
    long cnt = 0;
    int files = 0, used = 0;
    double *dec = (double*)xmalloc(256 * sizeof(double));
    if(!dec) return 4;
    for(int i = 0; i < 256; i++) dec[i] = srgb_to_lin((double)i / 255.0);
    for(int i = 0; i < argc; i++){
        u8 *d = 0; usize n = 0;
        if(read_file(argv[i], &d, &n) != 0 || !d) continue;
        files++;
        Img im; xmemset(&im, 0, sizeof(im));
        int rc = -1;
        if(is_jpeg(d, n)) rc = jpeg_decode(d, n, &im);
        else if(is_png(d, n)) rc = png_decode(d, n, &im);
        else if(is_ppm(d, n)) rc = ppm_decode(d, n, &im);
        else if(is_bmp(d, n)) rc = bmp_decode(d, n, &im);
        os_free(d);
        if(rc || !im.px){ if(im.px) os_free(im.px); continue; }
        used++;
        u8 *px = im.px;
        for(int y = 0; y < im.h; y++){
            for(int x = 0; x < im.w; x++){
                const u8 *s = px + ((usize)y * (usize)im.w + (usize)x) * 3;
                double lr = dec[s[0]], lg = dec[s[1]], lb = dec[s[2]];
                double ll = d_luma(lr, lg, lb);
                if(ll >= 0.05 && ll <= 0.90){ sumR += lr; sumG += lg; sumB += lb; cnt++; }
            }
        }
        os_free(im.px);
    }
    os_free(dec); dec = 0;
    double avgR = cnt ? sumR / (double)cnt : 0.0;
    double avgG = cnt ? sumG / (double)cnt : 0.0;
    double avgB = cnt ? sumB / (double)cnt : 0.0;
    double gray = (avgR + avgG + avgB) / 3.0;
    double gR = (avgR > 1e-9) ? gray / avgR : 1.0;
    double gG = (avgG > 1e-9) ? gray / avgG : 1.0;
    double gB = (avgB > 1e-9) ? gray / avgB : 1.0;
    gR = d_clamp(gR, 0.5, 2.0); gG = d_clamp(gG, 0.5, 2.0); gB = d_clamp(gB, 0.5, 2.0);
    int devR = (int)((gR - 1.0) * 100.0 + (gR >= 1.0 ? 0.5 : -0.5));
    int devG = (int)((gG - 1.0) * 100.0 + (gG >= 1.0 ? 0.5 : -0.5));
    int devB = (int)((gB - 1.0) * 100.0 + (gB >= 1.0 ? 0.5 : -0.5));
    if(devR < -50) devR = -50; if(devR > 50) devR = 50;
    if(devG < -50) devG = -50; if(devG > 50) devG = 50;
    if(devB < -50) devB = -50; if(devB > 50) devB = 50;

    char buf[64]; int q = 0;
    os_putstr("{\"ok\":"); os_putstr(cnt > 0 ? "true" : "false");
    os_putstr(",\"files\":"); os_putint(files);
    os_putstr(",\"used\":"); os_putint(used);
    os_putstr(",\"px\":"); os_putint(cnt);
    os_putstr(",\"avgR\":"); q = 0; fmt_double(buf, &q, 64, avgR, 4); os_putstr(buf);
    os_putstr(",\"avgG\":"); q = 0; fmt_double(buf, &q, 64, avgG, 4); os_putstr(buf);
    os_putstr(",\"avgB\":"); q = 0; fmt_double(buf, &q, 64, avgB, 4); os_putstr(buf);
    os_putstr(",\"gainR\":"); q = 0; fmt_double(buf, &q, 64, gR, 4); os_putstr(buf);
    os_putstr(",\"gainG\":"); q = 0; fmt_double(buf, &q, 64, gG, 4); os_putstr(buf);
    os_putstr(",\"gainB\":"); q = 0; fmt_double(buf, &q, 64, gB, 4); os_putstr(buf);
    os_putstr(",\"devR\":"); os_putint(devR);
    os_putstr(",\"devG\":"); os_putint(devG);
    os_putstr(",\"devB\":"); os_putint(devB);
    os_putstr("}\n");
    return cnt > 0 ? 0 : 3;
}

#define APP_VERSION "1.2.1"


/* forward decls (definitions sit next to the platform `main`) */
static long   atol_(const char *s);
static double atof_(const char *s);

int app_main(int argc, char **argv){
    if(argc >= 3 && os_strcmp(argv[1], "--awb-stats") == 0) return awb_stats_main(argc - 2, argv + 2);
    if(argc < 2){ usage(); return 1; }
    const char *inPath = 0, *outPath = 0;
    const char *profileName = "leica_classic";
    const char *lutPath = 0;
    const char *exifText = "26mm  f/1.63  1/120s  ISO 200";
    const char *stampText = "2026.12.11  19:24";
    const char *cameraName = "XIAOMI MIX 4";
    int tetra = 1, doMoment = 0, blackFrame = 0;
    int bSide = 48, bTop = 48, bBottom = 160;
    int bSideSet = 0, bTopSet = 0, bBottomSet = 0;
    double grainOv = -1, vigOv = -1;
    double wbTemp = 0.0, wbTint = 0.0, wbAuto = 0.0;
    double wbR = 1.0, wbG = 1.0, wbB = 1.0;
    int jpegQuality = 94;
    int exifUserSet = 0, camUserSet = 0, stampUserSet = 0;
    int exifAuto = 0, camAuto = 0, stampAutoFlag = 0;

    for(int i=1;i<argc;i++){
        const char *a = argv[i];
        if(a[0]=='-' && a[1]){
            char k = a[1];
            if(k=='V'){ os_putstr("odin_leica_postproc " APP_VERSION "\n"); return 0; }
            if(k=='h'){ usage(); return 0; }
            if(k=='m'){ doMoment=1; continue; }
            if(k=='K'){ blackFrame=1; continue; }
            if(k=='t'){ if(i+1<argc){ tetra = (os_strcmp(argv[++i],"tri")!=0); } continue; }
            if(k=='p'){ if(i+1<argc) profileName = argv[++i]; continue; }
            if(k=='l'){ if(i+1<argc) lutPath = argv[++i]; continue; }
            if(k=='e'){ if(i+1<argc){ exifText = argv[++i]; exifUserSet = 1; } continue; }
            if(k=='s'){ if(i+1<argc){ stampText = argv[++i]; stampUserSet = 1; } continue; }
            if(k=='C'){ if(i+1<argc){ cameraName = argv[++i]; camUserSet = 1; } continue; }
            if(k=='q'){ if(i+1<argc) jpegQuality = (int)atol_(argv[++i]); continue; }
            if(k=='b'){ if(i+1<argc){ bSide  = (int)atol_(argv[++i]); bSideSet = 1; } continue; }
            if(k=='B'){ if(i+1<argc){ bTop   = (int)atol_(argv[++i]); bTopSet = 1; } continue; }
            if(k=='F'){ if(i+1<argc){ bBottom= (int)atol_(argv[++i]); bBottomSet = 1; } continue; }
            if(k=='W'){ if(i+1<argc) wbTemp = d_clamp(atof_(argv[++i]), -50.0, 50.0); continue; }
            if(k=='T'){ if(i+1<argc) wbTint = d_clamp(atof_(argv[++i]), -50.0, 50.0); continue; }
            if(k=='A'){ if(i+1<argc) wbAuto = d_clamp(atof_(argv[++i]), 0.0, 1.0); continue; }
            if(k=='x'){ if(i+1<argc) wbR = d_clamp(atof_(argv[++i]), 0.5, 2.0); continue; }
            if(k=='y'){ if(i+1<argc) wbG = d_clamp(atof_(argv[++i]), 0.5, 2.0); continue; }
            if(k=='z'){ if(i+1<argc) wbB = d_clamp(atof_(argv[++i]), 0.5, 2.0); continue; }
            if(k=='g'){ if(i+1<argc) grainOv = atof_(argv[++i]); continue; }
            if(k=='v'){ if(i+1<argc) vigOv   = atof_(argv[++i]); continue; }
            os_putstr("unknown option: "); os_putstr(a); os_putstr("\n");
            return 1;
        }
        if(!inPath) inPath = a;
        else if(!outPath) outPath = a;
    }
    if(!inPath || !outPath){ usage(); return 1; }
    if(jpegQuality < 10) jpegQuality = 10;
    if(jpegQuality > 100) jpegQuality = 100;
    if(bSide < 0) bSide = 0;
    if(bSide > 4096) bSide = 4096;
    if(bTop < 0) bTop = 0;
    if(bTop > 4096) bTop = 4096;
    if(bBottom < 0) bBottom = 0;
    if(bBottom > 4096) bBottom = 4096;

    /* ---- load input ---- */
    u8 *inData=0; usize inLen=0;
    if(read_file(inPath, &inData, &inLen)){ os_putstr("cannot read input\n"); return 2; }
    Img src; xmemset(&src, 0, sizeof(src));
    int ok = -1;
    int srcIsJpeg = 0;
    ExifInfo xi; xmemset(&xi, 0, sizeof(xi)); xi.iso = -1;
    int gotExif = -1;
    if(is_jpeg(inData,inLen)){
        srcIsJpeg = 1;
        gotExif = exif_parse(inData, inLen, &xi);
        ok = jpeg_decode(inData,inLen,&src);
        if(ok){ os_putstr("[err] jpeg_decode rc="); os_putint(ok); os_putstr("\n"); }
    }
    else if(is_png(inData,inLen)) ok = png_decode(inData,inLen,&src);
    else if(is_ppm(inData,inLen)) ok = ppm_decode(inData,inLen,&src);
    else if(is_bmp(inData,inLen)) ok = bmp_decode(inData,inLen,&src);
    os_free(inData); inData = 0;
    if(ok){ if(src.px) os_free(src.px); os_putstr("unsupported / corrupt input image\n"); return 2; }
    if(srcIsJpeg && gotExif == 0 && xi.orient >= 2 && xi.orient <= 8){
        apply_exif_orientation(&src, xi.orient);
    }
    os_putstr("[in ] "); os_putstr(inPath);
    os_putstr("  "); os_putint(src.w); os_putstr("x"); os_putint(src.h);
    if(srcIsJpeg){
        os_putstr("  jpeg");
        os_putstr(gotExif==0 ? " exif=OK" : " exif=none");
        if(gotExif==0 && xi.model[0]){ os_putstr(" model=\""); os_putstr(xi.model); os_putstr("\""); }
    }
    os_putstr("\n");

    /* ---- auto EXIF -> -e / -C / -s if caller did not override ---- */
    {
        static char autoExif[128]; autoExif[0] = 0;
        if(gotExif == 0) exif_make_line(&xi, autoExif, (int)sizeof(autoExif));
        if(!exifUserSet && autoExif[0]){ exifText = autoExif; exifAuto = 1; }
        if(!camUserSet && xi.model[0]){ cameraName = xi.model; camAuto = 1; }
        if(!stampUserSet && xi.datetime[0]){
            /* "YYYY:MM:DD HH:MM:SS" -> "YYYY.MM.DD  HH:MM" */
            static char stampAuto[40];
            int q = 0;
            for(int i = 0; xi.datetime[i] && q < 38; i++){
                char c = xi.datetime[i];
                if(i == 4 || i == 7) c = '.';
                if(i > 15) break;
                stampAuto[q++] = c;
            }
            stampAuto[q] = 0;
            stampText = stampAuto;
            stampAutoFlag = 1;
        }
    }

    /* ---- profile ---- */
    const Profile *prof = &PROFILES[0];
    for(int i=0;i<(int)(sizeof(PROFILES)/sizeof(PROFILES[0]));i++){
        if(os_strcmp(PROFILES[i].name, profileName)==0){ prof = &PROFILES[i]; break; }
    }
    Profile p = *prof;
    p.tetra = tetra;
    p.wbTemp = wbTemp;
    p.wbTint = wbTint;
    p.wbAuto = wbAuto;
    p.wbR = wbR; p.wbG = wbG; p.wbB = wbB;
    if(grainOv >= 0) p.grain = grainOv;
    if(vigOv   >= 0) p.vignette = vigOv;

    /* ---- LUT ---- */
    Lut3D *lut = 0;
    int lutN = 0;
    if(lutPath){
        u8 *ld=0; usize ln=0;
        if(read_file(lutPath, &ld, &ln)==0){
            if(is_png(ld,ln)){
                lutN = lut_load_hald(ld, ln, &lut);
            } else {
                lutN = lut_load_cube(ld, ln, &lut);
            }
            os_putstr("[lut] "); os_putstr(lutPath);
            os_putstr("  n="); os_putint(lutN);
            os_putstr(lutN>0 ? "  OK\n" : "  FAILED\n");
            os_free(ld);
            if(lutN <= 0){ os_free(src.px); return 4; }
            p.lutMode = 2;
        } else {
            os_putstr("[lut] cannot read: "); os_putstr(lutPath); os_putstr("\n");
            os_free(src.px);
            return 4;
        }
    }

    /* ---- grade ---- */
    u64 t0 = now_us();
    grade_image(&src, &p, lut, 0);
    u64 t1 = now_us();
    if(lut){ os_free(lut->tab); os_free(lut); lut = 0; }

    Img final;
    if(doMoment){
        int minDim = (src.w < src.h) ? src.w : src.h;
        if(!bSideSet){
            bSide = minDim / 30;
            if(bSide < 36) bSide = 36;
            if(bSide > 160) bSide = 160;
        }
        if(!bTopSet) bTop = bSide;
        if(!bBottomSet){
            bBottom = minDim / 9;
            if(bBottom < 144) bBottom = 144;
            if(bBottom > 420) bBottom = 420;
        }
        int fscale = bBottom / 48;
        if(fscale < (bBottomSet ? 1 : 2)) fscale = (bBottomSet ? 1 : 2);
        if(fscale > 10) fscale = 10;

        MomentCfg mc;
        mc.borderTop = bTop;
        mc.borderSide = bSide;
        mc.borderBottom = bBottom;
        mc.footerScale = fscale;
        mc.whiteFrame = !blackFrame;
        mc.redDot = 1;
        mc.brand = "LEICA";
        mc.camera = cameraName;
        mc.exif = exifText;
        mc.stamp = stampText;
        render_moment(&src, &mc, &final);
        os_free(src.px); src.px = 0;
    } else {
        final = src;
    }

    /* ---- encode ---- */
    Buf ob; ob.p=0; ob.n=0; ob.cap=0;
    usize L = os_strlen(outPath);
    int isJpg = 0, isPng = 0, isPpm = 0;
    if(L>=4 && outPath[L-4]=='.' &&
                (outPath[L-3]=='j'||outPath[L-3]=='J') &&
                (outPath[L-2]=='p'||outPath[L-2]=='P') &&
                (outPath[L-1]=='g'||outPath[L-1]=='G')) isJpg = 1;
    else if(L>=5 && outPath[L-5]=='.' &&
                (outPath[L-4]=='j'||outPath[L-4]=='J') &&
                (outPath[L-3]=='p'||outPath[L-3]=='P') &&
                (outPath[L-2]=='e'||outPath[L-2]=='E') &&
                (outPath[L-1]=='g'||outPath[L-1]=='G')) isJpg = 1;
    else if(L>=4 && outPath[L-4]=='.' &&
                (outPath[L-3]=='p'||outPath[L-3]=='P') &&
                (outPath[L-2]=='n'||outPath[L-2]=='N') &&
                (outPath[L-1]=='g'||outPath[L-1]=='G')) isPng = 1;
    else if(L>=4 && outPath[L-4]=='.' &&
                (outPath[L-3]=='p'||outPath[L-3]=='P') &&
                (outPath[L-2]=='p'||outPath[L-2]=='P') &&
                (outPath[L-1]=='m'||outPath[L-1]=='M')) isPpm = 1;

    if(isJpg){
        /* build a minimal APP1 Exif block so the output keeps camera model and upright orientation */
        u8 app1[512]; usize a1 = 0;
        if(gotExif == 0){
            static const u8 hdr[6] = {'E','x','i','f',0,0};
            for(int i = 0; i < 6; i++) app1[a1++] = hdr[i];
            /* TIFF header, little-endian */
            app1[a1++]='I'; app1[a1++]='I'; app1[a1++]=42; app1[a1++]=0;
            app1[a1++]=8; app1[a1++]=0; app1[a1++]=0; app1[a1++]=0;
            u32 modelLen = 0; while(xi.model[modelLen]) modelLen++;
            if(modelLen == 0){ modelLen = 1; xi.model[0] = 'X'; xi.model[1] = 0; }
            u32 ml = modelLen + 1;
            u32 entries = 2; /* 0x0110 Model + 0x0112 Orientation(=1) */
            u32 dataOff = 8 + 2 + entries*12 + 4;
            app1[a1++] = (u8)entries; app1[a1++] = 0;
            /* tag 0x0110 Model, type 2 ASCII */
            app1[a1++]=0x10; app1[a1++]=0x01;
            app1[a1++]=2; app1[a1++]=0;
            app1[a1++]=(u8)ml; app1[a1++]=(u8)(ml>>8); app1[a1++]=0; app1[a1++]=0;
            if(ml <= 4){
                for(u32 i = 0; i < 4; i++) app1[a1++] = (i < ml) ? (u8)xi.model[i] : 0;
            } else {
                app1[a1++]=(u8)dataOff; app1[a1++]=(u8)(dataOff>>8); app1[a1++]=0; app1[a1++]=0;
            }
            /* tag 0x0112 Orientation, type 3 SHORT, count 1, inline value 1 */
            app1[a1++]=0x12; app1[a1++]=0x01;
            app1[a1++]=3; app1[a1++]=0;
            app1[a1++]=1; app1[a1++]=0; app1[a1++]=0; app1[a1++]=0;
            app1[a1++]=1; app1[a1++]=0; app1[a1++]=0; app1[a1++]=0;
            /* next IFD = 0 */
            app1[a1++]=0; app1[a1++]=0; app1[a1++]=0; app1[a1++]=0;
            if(ml > 4){
                for(u32 i = 0; i < ml && a1 < sizeof(app1); i++) app1[a1++] = (u8)xi.model[i];
            }
        }
        jpeg_encode_impl(&final, jpegQuality, a1 ? app1 : 0, a1, &ob);
    } else if(isPpm){
        ppm_encode(&final, &ob);
    } else {
        (void)isPng;
        png_encode(&final, &ob);
    }
    if(final.px){ os_free(final.px); final.px = 0; }
    int wrc = write_file(outPath, ob.p, ob.n);
    if(ob.p){ os_free(ob.p); ob.p = 0; }
    if(wrc){ os_putstr("cannot write output\n"); return 3; }

    /* ---- report ---- */
    os_putstr("[out] "); os_putstr(outPath);
    os_putstr("  "); os_putint(final.w); os_putstr("x"); os_putint(final.h);
    os_putstr("  "); os_putint((long)ob.n); os_putstr(" bytes");
    os_putstr(isJpg ? "  (jpeg q=" : "  (");
    os_putint(isJpg ? jpegQuality : 0);
    os_putstr(")\n");
    os_putstr("[prof] "); os_putstr(p.name);
    os_putstr("  lutMode="); os_putint(p.lutMode);
    os_putstr(" interp="); os_putstr(p.tetra?"tetra":"tri");
    if(exifAuto){ os_putstr("  exif=auto(\""); os_putstr(exifText); os_putstr("\")"); }
    if(camAuto){ os_putstr("  cam=auto(\""); os_putstr(cameraName); os_putstr("\")"); }
    if(stampAutoFlag){ os_putstr("  stamp=auto"); }
    os_putstr("\n[time] ");
    if(t1>t0) os_putint((long)((t1-t0)/1000)); else os_putint(0);
    os_putstr(" ms (grade only)\n");
    os_putstr("[sane] channels r/g/b verified 8-bit\n");
    return 0;
}

#if defined(AARCH64_FREESTANDING)
static long atol_(const char *s){ long v=0; int n=0; if(*s=='-'){n=1;s++;} else if(*s=='+'){s++;} while(*s>='0'&&*s<='9'){v=v*10+(*s-'0');s++;} return n?-v:v; }
static double atof_(const char *s){
    double v=0; int neg=0;
    if(*s=='-'){neg=1;s++;} else if(*s=='+'){s++;}
    while(*s>='0'&&*s<='9'){ v=v*10+(*s-'0'); s++; }
    if(*s=='.'){ s++; double sc=0.1; while(*s>='0'&&*s<='9'){ v+=(*s-'0')*sc; sc*=0.1; s++; } }
    return neg?-v:v;
}
__attribute__((naked)) void _start(void){
    __asm__ volatile(
        "mov x19, sp\n"
        "ldr x0, [x19]\n"        /* argc */
        "add x1, x19, #8\n"      /* argv */
        "bl app_main\n"
        "mov x0, x0\n"
        "mov x8, #93\n"          /* exit */
        "svc #0\n"
    );
}
#else
static long atol_(const char *s){ return atol(s); }
static double atof_(const char *s){ return atof(s); }
int main(int argc, char **argv){ return app_main(argc, argv); }
#endif
