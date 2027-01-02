// Android CPU comparison. Both targets use the same source and FP contraction is disabled.
#include <stdint.h>
#include <time.h>
#include <stdio.h>
#define NOINLINE __attribute__((noinline))
enum { N=4096, STEPS=128 };
typedef float V __attribute__((vector_size(16)));
static V pos[N], skinned[N], bone[64][4];
static float w[N], x[N],y[N], vx[N],vy[N];
static uint32_t id[N], vis[N];
static uint64_t now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec*1000000000 + t.tv_nsec;
}
static unsigned hash(const void *ptr, unsigned n) {
    const unsigned char *p=ptr;
    unsigned r=0;
    for(unsigned i=0;i<n;i++) r=r*33+p[i];
    return r;
}
static uint32_t seed;
static unsigned next(void){
    seed=1664525*seed+1013904223;
    return seed>>8;
}
static float uniform(void){return (next()%1024)*0x1p-10f;}
static void init(unsigned trial) {
    seed=trial+23;
    for(unsigned i=0;i<N;i++) {
        x[i]=uniform()*2-1; y[i]=uniform()*2;
        vx[i]=uniform()*4-2; vy[i]=uniform()*4-2;
        float z=uniform()*2-1;
        pos[i]=(V){x[i],y[i]-1,z,1};
        w[i]=uniform(); id[i]=next()%64;
    }
    for(unsigned j=0;j<64;j++) for(unsigned k=0;k<4;k++) {
        for(unsigned r=0;r<4;r++) bone[j][k][r]=r==3?(k==3):((r==k)+uniform()*.25f-.125f);
    }
}
static NOINLINE void physics(void){
    for(int s=0;s<STEPS;s++) for(int i=0;i<N;i++){
        float u=vx[i],v=vy[i]-(9.81f/120);
        float a=x[i]+u*(1.f/120),b=y[i]+v*(1.f/120);
        if(a>1||a< -1) {u*=-.95f; a=a>1?2-a:-2-a;}
        if(b<0){v*=-.8f; b=-b;u*=.97f;}
        x[i]=a;y[i]=b;vx[i]=u;vy[i]=v;
    }
}
static inline V transform(V *m,V p){
    return m[0]*p[0]+m[1]*p[1]+m[2]*p[2]+m[3];
}
static NOINLINE void skin(void){
    for(int s=0;s<STEPS;s++){
        bone[s&63][3][0]+=0.003f;
        for(int i=0;i<N;i++){
            unsigned a=id[i],b=(a+1)&63;
            V l=transform(bone[a],pos[i]),r=transform(bone[b],pos[i]);
            skinned[i]=l+(r-l)*w[i];
        }
    }
}
static NOINLINE void cull(void){
    for(int i=0;i<N;i++) vis[i]=0;
    for(int s=0;s<STEPS;s++){
        float cam=s/128.f-.5f;
        for(int i=0;i<N;i++){
            float d=pos[i][2]+.6f, a=pos[i][0]-cam,b=pos[i][1];
            if(d<.1f || d>1.4f || a< -d || a>d || b< -.6f*d || b>.6f*d)continue;
            vis[i]++;
        }
    }
}
int main(void){
    for(unsigned j=0;j<10;j++){
        init(j);
        uint64_t t=now(); physics(); uint64_t p=now(); skin(); uint64_t q=now(); cull(); uint64_t r=now();
        printf("trial %u %lu %lu %lu %u %u %u\n",j,(unsigned long)(p-t),(unsigned long)(q-p),(unsigned long)(r-q),
            hash(x,sizeof x)^hash(y,sizeof y)^hash(vx,sizeof vx)^hash(vy,sizeof vy),hash(skinned,sizeof skinned),hash(vis,sizeof vis));
    }
}
