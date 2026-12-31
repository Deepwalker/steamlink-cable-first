// Runs Valve's own "send to every link" and "headset report" code on stand-in objects.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <link.h>
static uint8_t *B;
static int nop(void){return 0;}
static uint8_t *mk(int fam,const void*a,int n){uint8_t*l=calloc(1,0x400);*(void**)l=B+0x2b0dd0;*(uint16_t*)(l+0xc0)=fam;memcpy(l+(fam==2?0xc4:0xc8),a,n);*(int*)(l+0x254)=n;*(int*)(l+0x258)=-1;*(void**)(l+0x260)=malloc(0x1900000);return l;}
static int took(uint8_t*l){int w=*(int*)(l+0x27c);*(int*)(l+0x27c)=0;*(int*)(l+0x278)=0;return w;}
int main(int c,char**v){
  void*h=dlopen(v[1],RTLD_NOW|RTLD_LOCAL); if(!h){puts(dlerror());return 1;}
  void*(*f)(const char*,int*)=dlsym(h,"HmdDriverFactory"); int e=0; void*p=f("IServerTrackedDeviceProvider_004",&e);
  printf("driver answers SteamVR: %s (err %d)\n",p?"yes":"NO",e); printf("nonsense name: %s\n",f("nope",&e)?"??":"refused");
  struct link_map*m=0; void*o=dlopen(v[2],RTLD_NOW|RTLD_NOLOAD); if(!o){puts("original not loaded");return 1;} dlinfo(o,RTLD_DI_LINKMAP,&m); B=(uint8_t*)m->l_addr;
  printf("table entry: %s\n",*(void**)(B+0x2b0dd0+40)==B+0xbfd50?"Valve's":"ours"); if(c>3) goto out;
  void(*flush)(void*,int)=(void*)(B+0xc1d10); void(*report)(void*,void*)=(void*)(B+0xc2110);
  uint8_t*u=calloc(1,0x80600),*ob=calloc(1,0x4000); void**vt=calloc(64,8); for(int i=0;i<64;i++)vt[i]=nop; *(void**)ob=vt; *(void**)(ob+0x1e8+8)=calloc(1,0x4000); *(void**)(u+0x58)=ob; *(void**)(u+0x490)=calloc(1,0x10000);
  uint8_t*wifi=mk(2,"\xc0\xa8\x00\x02",4),*cab=mk(2,"\x0a\x56\x0d\x25",4),*six=mk(10,"\xfe\x80\0\0\0\0\0\0\0\0\0\0\0\0\0\x01",16);
  struct{const char*n;uint8_t*a,*b;int mask,rst;}S[]={{"both links, no report from the headset yet",wifi,cab,0,0},{"headset confirms the cable",wifi,cab,3,1},{"cable goes silent, Wi-Fi confirmed",wifi,cab,1,1},{"cable is back",wifi,cab,2,1},{"cable unplugged (link gone)",wifi,0,1,1},{"Wi-Fi only, always",wifi,0,1,1},{"cable with an IPv6 address",wifi,six,3,1},{"cable listed first",cab,wifi,1,1}};
  for(unsigned s=0;s<sizeof S/sizeof*S;s++){ *(void**)(u+0x3b8)=S[s].a; *(void**)(u+0x3c0)=S[s].b; long w[2]={0,0},k[2]={0,0};
    for(int i=0;i<3500;i++){ if(S[s].mask&&i%5==0){struct{int a;uint16_t m,x;int first;}r={0,S[s].mask,0,0};report(u,&r);} if(S[s].rst&&i%900==899){for(int q=0;q<2;q++){uint8_t*l=*(void**)(u+0x3b8+8*q);if(l){*(int*)(l+0x20)=*(int*)(l+0x10);*(int*)(l+0x10)=0;}}}
      *(int*)(u+0x4a0)=0; *(int*)(u+0x49c)=1200; flush(u,5); for(int q=0;q<2;q++){uint8_t*l=*(void**)(u+0x3b8+8*q); if(l){int t=took(l); w[q]+=t>0; if(i>=2750)k[q]+=t>0;}} usleep(1000);}
    int cf=S[s].a==cab; long W=cf?k[1]:k[0],Q=cf?k[0]:k[1]; printf("%-46s last 750 packets: Wi-Fi %3ld, cable %3ld\n",S[s].n,W,Q);}
  uint8_t*l=wifi; *(void**)(u+0x3b8)=l; *(void**)(u+0x3c0)=cab; l[0x40]=1; *(int*)(u+0x49c)=1200; flush(u,5); printf("a paused link still gets nothing: %s\n",took(l)?"NO":"yes");
out: dlclose(o); dlclose(h); puts("unloaded cleanly"); return 0; }
