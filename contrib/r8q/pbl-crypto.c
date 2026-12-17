/*
 * PBL crypto service stub for the r8q stock-boot PBL emulation.
 *
 * XBL_SEC copies a 0x80-byte crypto ops table from PBL info+0xf8
 * to 0x146abf90 and calls it for SMC 0x82000215 hash operations
 * (init/deinit at +0x08/+0x10, hash_init/free/update/final at
 * +0x28/+0x30/+0x38/+0x40).  The real table points into the
 * Qualcomm bootrom, which is the one piece Augustus authorised
 * stubbing; this freestanding SHA-256/SHA-384 implementation is
 * that stub.  It is compiled for AArch64 at 0x14662000 and the
 * resulting bytes are embedded in hw/arm/r8q.c:
 *
 *   clang --target=aarch64-linux-android21 -ffreestanding \
 *     -fno-builtin -fno-stack-protector -O2 -fPIC -c pbl-crypto.c
 *   ld.lld -Ttext=0x14662000 --oformat binary -o crypto.bin crypto.o
 *
 * Entry offsets in the blob: init 0x00, deinit 0x08,
 * hash_init 0x10, hash_free 0xbc, hash_update 0xc4,
 * hash_final 0x554.  Calling conventions reverse-engineered
 * from XBL_SEC wrappers 0x146a22cc..0x146a24d4: hash_init
 * takes a pointer to a context holder whose first word points
 * at a 0x600-byte context buffer, plus an algorithm id
 * (2 = SHA-256, 3 = SHA-384); update/final take the holder
 * and scatter lists of {ptr, len}.  The wrappers store len
 * with a 32-bit store (146a2418/146a248c), leaving the upper
 * half of the slot as stale stack, so len must be read as
 * u32, never u64.
 */

typedef unsigned long u64; typedef unsigned int u32; typedef unsigned char u8;
struct scatter { const u8 *ptr; u32 len; u32 pad; };
struct ctx { u64 h[8]; u32 h256[8]; u64 len; u8 buf[128]; u32 buflen; u32 algo; };
static const u64 K512[80]={
0x428a2f98d728ae22ULL,0x7137449123ef65cdULL,0xb5c0fbcfec4d3b2fULL,0xe9b5dba58189dbbcULL,0x3956c25bf348b538ULL,0x59f111f1b605d019ULL,0x923f82a4af194f9bULL,0xab1c5ed5da6d8118ULL,0xd807aa98a3030242ULL,0x12835b0145706fbeULL,0x243185be4ee4b28cULL,0x550c7dc3d5ffb4e2ULL,0x72be5d74f27b896fULL,0x80deb1fe3b1696b1ULL,0x9bdc06a725c71235ULL,0xc19bf174cf692694ULL,0xe49b69c19ef14ad2ULL,0xefbe4786384f25e3ULL,0x0fc19dc68b8cd5b5ULL,0x240ca1cc77ac9c65ULL,0x2de92c6f592b0275ULL,0x4a7484aa6ea6e483ULL,0x5cb0a9dcbd41fbd4ULL,0x76f988da831153b5ULL,0x983e5152ee66dfabULL,0xa831c66d2db43210ULL,0xb00327c898fb213fULL,0xbf597fc7beef0ee4ULL,0xc6e00bf33da88fc2ULL,0xd5a79147930aa725ULL,0x06ca6351e003826fULL,0x142929670a0e6e70ULL,0x27b70a8546d22ffcULL,0x2e1b21385c26c926ULL,0x4d2c6dfc5ac42aedULL,0x53380d139d95b3dfULL,0x650a73548baf63deULL,0x766a0abb3c77b2a8ULL,0x81c2c92e47edaee6ULL,0x92722c851482353bULL,0xa2bfe8a14cf10364ULL,0xa81a664bbc423001ULL,0xc24b8b70d0f89791ULL,0xc76c51a30654be30ULL,0xd192e819d6ef5218ULL,0xd69906245565a910ULL,0xf40e35855771202aULL,0x106aa07032bbd1b8ULL,0x19a4c116b8d2d0c8ULL,0x1e376c085141ab53ULL,0x2748774cdf8eeb99ULL,0x34b0bcb5e19b48a8ULL,0x391c0cb3c5c95a63ULL,0x4ed8aa4ae3418acbULL,0x5b9cca4f7763e373ULL,0x682e6ff3d6b2b8a3ULL,0x748f82ee5defb2fcULL,0x78a5636f43172f60ULL,0x84c87814a1f0ab72ULL,0x8cc702081a6439ecULL,0x90befffa23631e28ULL,0xa4506cebde82bde9ULL,0xbef9a3f7b2c67915ULL,0xc67178f2e372532bULL,0xca273eceea26619cULL,0xd186b8c721c0c207ULL,0xeada7dd6cde0eb1eULL,0xf57d4f7fee6ed178ULL,0x06f067aa72176fbaULL,0x0a637dc5a2c898a6ULL,0x113f9804bef90daeULL,0x1b710b35131c471bULL,0x28db77f523047d84ULL,0x32caab7b40c72493ULL,0x3c9ebe0a15c9bebcULL,0x431d67c49c100d4cULL,0x4cc5d4becb3e42b6ULL,0x597f299cfc657e2aULL,0x5fcb6fab3ad6faecULL,0x6c44198c4a475817ULL};
static const u32 K256[64]={
0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
static u64 rotr64(u64 x,int n){return (x>>n)|(x<<(64-n));}
static u32 rotr32(u32 x,int n){return (x>>n)|(x<<(32-n));}
static void block512(struct ctx*c,const u8*p){
 u64 w[80]; int i;
 for(i=0;i<16;i++){u64 v=0;int j;for(j=0;j<8;j++)v=(v<<8)|p[i*8+j];w[i]=v;}
 for(i=16;i<80;i++){u64 s0=rotr64(w[i-15],1)^rotr64(w[i-15],8)^(w[i-15]>>7);u64 s1=rotr64(w[i-2],19)^rotr64(w[i-2],61)^(w[i-2]>>6);w[i]=w[i-16]+s0+w[i-7]+s1;}
 u64 a=c->h[0],b=c->h[1],d=c->h[2],e=c->h[3],f=c->h[4],g=c->h[5],h=c->h[6],i2=c->h[7];
 for(i=0;i<80;i++){u64 S1=rotr64(f,14)^rotr64(f,18)^rotr64(f,41);u64 ch=(f&g)^((~f)&h);u64 t1=i2+S1+ch+K512[i]+w[i];u64 S0=rotr64(a,28)^rotr64(a,34)^rotr64(a,39);u64 mj=(a&b)^(a&d)^(b&d);u64 t2=S0+mj;i2=h;h=g;g=f;f=e+t1;e=d;d=b;b=a;a=t1+t2;}
 c->h[0]+=a;c->h[1]+=b;c->h[2]+=d;c->h[3]+=e;c->h[4]+=f;c->h[5]+=g;c->h[6]+=h;c->h[7]+=i2;
}
static void block256(struct ctx*c,const u8*p){
 u32 w[64]; int i;
 for(i=0;i<16;i++){u32 v=0;int j;for(j=0;j<4;j++)v=(v<<8)|p[i*4+j];w[i]=v;}
 for(i=16;i<64;i++){u32 s0=rotr32(w[i-15],7)^rotr32(w[i-15],18)^(w[i-15]>>3);u32 s1=rotr32(w[i-2],17)^rotr32(w[i-2],19)^(w[i-2]>>10);w[i]=w[i-16]+s0+w[i-7]+s1;}
 u32 a=c->h256[0],b=c->h256[1],d=c->h256[2],e=c->h256[3],f=c->h256[4],g=c->h256[5],h=c->h256[6],i2=c->h256[7];
 for(i=0;i<64;i++){u32 S1=rotr32(f,6)^rotr32(f,11)^rotr32(f,25);u32 ch=(f&g)^((~f)&h);u32 t1=i2+S1+ch+K256[i]+w[i];u32 S0=rotr32(a,2)^rotr32(a,13)^rotr32(a,22);u32 mj=(a&b)^(a&d)^(b&d);u32 t2=S0+mj;i2=h;h=g;g=f;f=e+t1;e=d;d=b;b=a;a=t1+t2;}
 c->h256[0]+=a;c->h256[1]+=b;c->h256[2]+=d;c->h256[3]+=e;c->h256[4]+=f;c->h256[5]+=g;c->h256[6]+=h;c->h256[7]+=i2;
}
static int blksz(struct ctx*c){return c->algo==2?64:128;}
static void feed(struct ctx*c,const u8*p,u64 n){
 c->len+=n;
 while(n){u32 take=blksz(c)-c->buflen; if(take>n)take=n; u32 i; for(i=0;i<take;i++)c->buf[c->buflen+i]=p[i]; c->buflen+=take;p+=take;n-=take;
  if(c->buflen==(u32)blksz(c)){ if(c->algo==2)block256(c,c->buf); else block512(c,c->buf); c->buflen=0; }}
}
int pbl_crypto_init(void){return 0;}
int pbl_crypto_deinit(void){return 0;}
int pbl_hash_init(void **pp,int algo){
 struct ctx *c=*(struct ctx**)*pp; int i;
 c->len=0;c->buflen=0;c->algo=algo;
 if(algo==2){static const u32 h[8]={0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};for(i=0;i<8;i++)c->h256[i]=h[i];}
 else if(algo==3){static const u64 h[8]={0xcbbb9d5dc1059ed8ULL,0x629a292a367cd507ULL,0x9159015a3070dd17ULL,0x152fecd8f70e5939ULL,0x67332667ffc00b31ULL,0x8eb44a8768581511ULL,0xdb0c2e0d64f98fa7ULL,0x47b5481dbefa4fa4ULL};for(i=0;i<8;i++)c->h[i]=h[i];}
 else if(algo==4){static const u64 h[8]={0x6a09e667f3bcc908ULL,0xbb67ae8584caa73bULL,0x3c6ef372fe94f82bULL,0xa54ff53a5f1d36f1ULL,0x510e527fade682d1ULL,0x9b05688c2b3e6c1fULL,0x1f83d9abfb41bd6bULL,0x5be0cd19137e2179ULL};for(i=0;i<8;i++)c->h[i]=h[i];}
 else return -1;
 return 0;
}
int pbl_hash_free(void *p){(void)p;return 0;}
int pbl_hash_update(void *arg,struct scatter *sg,u32 count){
 struct ctx *c=*(struct ctx**)arg; u32 i;
 for(i=0;i<count;i++)feed(c,sg[i].ptr,sg[i].len);
 return 0;
}
int pbl_hash_final(void *arg,struct scatter **sgp,u32 outlen){
 struct ctx *c=*(struct ctx**)arg; struct scatter *sg=*sgp; u8 *out=(u8*)sg->ptr;
 u64 bits=c->len*8; u8 pad=0x80; u8 zero=0; int i;
 feed(c,&pad,1);
 if(c->algo==2){while(c->buflen!=56)feed(c,&zero,1); u8 lb[8]; for(i=0;i<8;i++)lb[i]=(bits>>(56-8*i))&0xff; feed(c,lb,8);
  for(i=0;i<8;i++){int j;for(j=0;j<4;j++){u32 idx=i*4+j; if(idx<outlen)out[idx]=(c->h256[i]>>(24-8*j))&0xff;}}}
 else {while(c->buflen!=112)feed(c,&zero,1); u8 lb[16]; for(i=0;i<16;i++)lb[i]=i<8?0:(bits>>(56-8*(i-8)))&0xff; feed(c,lb,16);
  for(i=0;i<8;i++){int j;for(j=0;j<8;j++){u32 idx=i*8+j; if(idx<outlen)out[idx]=(c->h[i]>>(56-8*j))&0xff;}}}
 return 0;
}
