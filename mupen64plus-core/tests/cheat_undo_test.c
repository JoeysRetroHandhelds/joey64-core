/* cheat.c on a PC with a stand-in console: a cheat turned off mid-game puts back what the game had there, also after a
 * state load, an undone load, rewind, run-ahead and a reset, with the originals a save state keeps
 * (joey64_cheat_originals). bare() is a state without them. Run cheat_undo_test.sh; it ends with "0 failed". */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>
#include "main/cheat.c"
static int inv, fails, gs; static unsigned last_inv;
int event_gameshark_active(void){return gs;}
void DebugMessage(int l,const char*m,...){}
void invalidate_r4300_cached_code(struct r4300_core*r,uint32_t a,size_t n){inv++;last_inv=a;}
struct device g_dev;
static uint32_t ram[1<<22]; typedef struct { uint32_t r[1<<21]; unsigned char b[1<<18]; size_t n; } St; static St S1,S2;  static struct cheat_ctx C; static struct r4300_core* R;
#define W(a) ram[((a)&0xffffff)>>2]
#define CK(e) do{ if(!(e)){fails++;printf("FAIL line %d: %s\n",__LINE__,#e);} else ok++; }while(0)
static int ok;
static void list(int n,...){ va_list v; va_start(v,n); cheat_list_changing(); cheat_delete_all(&C);
  for(int i=0;i<n;i++){ const char*s=va_arg(v,const char*); m64p_cheat_code c[64]; int k=0,o; unsigned a,b; while(sscanf(s,"%x %x%n",&a,&b,&o)==2){c[k].address=a;c[k].value=b;k++;s+=o;} char nm[16]; sprintf(nm,"cheat_%d",i); cheat_add_new(&C,nm,c,k);} va_end(v);}
static void vi(void){cheat_apply_cheats(&C,R,ENTRY_VI);} static void one(void){cheat_undo_removed(&C,R);} static void frame(void){one(); if(!cheat_later_runs) return; while(cheat_later_runs) one();}
static void reset(void){cheat_delete_all(&C);cheat_uninit(&C);cheat_init(&C);memset(ram,0,sizeof ram);inv=0;}
static void save(St*s){ memcpy(s->r,ram,sizeof s->r); s->n=joey64_cheat_originals(s->b,sizeof s->b); if(s->n>sizeof s->b) abort(); }
static void load(St*s,int l){ memcpy(ram,s->r,sizeof s->r); joey64_cheat_originals_set(s->b,s->n,l); } static void bare(St*s){ memcpy(ram,s->r,sizeof s->r); joey64_cheat_originals_set(NULL,0,1); }
int main(void){ g_dev.rdram.dram=ram; g_dev.rdram.dram_size=0x800000; R=&g_dev.r4300; R->rdram=&g_dev.rdram; cheat_init(&C);
  const char*P="81100000 3C01 81100002 3F40 81100004 0000";
  /* code patch, applied before the game loads its code */
  reset(); list(1,P); frame(); vi(); W(0x100000)=0x3C013FAA; W(0x100004)=0x44810000; vi(); CK(W(0x100000)==0x3C013F40); CK(W(0x100004)==0x00000000);
  inv=0; list(0); frame(); CK(W(0x100000)==0x3C013FAA); CK(W(0x100004)==0x44810000); CK(inv==2);
  for(int i=0;i<5;i++){ list(1,P); frame(); vi(); CK(W(0x100000)==0x3C013F40&&W(0x100004)==0); vi(); list(0); frame(); CK(W(0x100000)==0x3C013FAA&&W(0x100004)==0x44810000); }
  /* another cheat turned off or on, this one stays: nothing written back, no recompile */
  reset(); W(0x100000)=0x3C013FAA; W(0x200000)=5; list(2,P,"81200002 0063"); frame(); vi(); inv=0; list(1,P); frame(); CK(W(0x100000)==0x3C013F40); CK(W(0x200000)==5); CK(inv==1); vi(); CK(inv==1); list(0); frame(); CK(W(0x100000)==0x3C013FAA);
  /* the same address, another value (a 60 fps option): the original survives the change */
  reset(); W(0x100000)=0x3C013FAA; list(1,"81100002 1111"); frame(); vi(); list(1,"81100002 2222"); frame(); CK(W(0x100000)==0x3C011111); vi(); CK(W(0x100000)==0x3C012222); list(0); frame(); CK(W(0x100000)==0x3C013FAA);
  /* the game wrote it after the cheat: left alone */
  reset(); W(0x300000)=100; list(1,"81300002 03E7"); frame(); vi(); CK(W(0x300000)==999); W(0x300000)=42; list(0); frame(); CK(W(0x300000)==42);
  /* a counter the game keeps lowering: the game's own last value, never half of two */
  reset(); W(0x300000)=0x10105; list(1,"81300000 0000 81300002 03E7"); frame(); vi(); W(0x300000)=0x3E6; vi(); CK(W(0x300000)==999); list(0); frame(); CK(W(0x300000)==0x3E6);
  /* button code: written while held; after it the game's value; then off */
  reset(); W(0x400000)=0; W(0x500000)=7; const char*B="D1400000 0020 81500002 0063"; list(1,B); frame(); vi(); CK(W(0x500000)==7); W(0x400000)=0x00200000; vi(); CK(W(0x500000)==0x63); W(0x400000)=0; vi(); CK(W(0x500000)==0x63); list(0); frame(); CK(W(0x500000)==7);
  /* ... the game wrote over it, later it reaches the same value by itself: off leaves it */
  reset(); W(0x500000)=7; W(0x400000)=0x00200000; list(1,B); frame(); vi(); W(0x400000)=0; W(0x500000)=8; vi(); W(0x500000)=0x63; vi(); list(0); frame(); CK(W(0x500000)==0x63);
  /* the GameShark button: the app sends 80/81 while held, 88/89 after: letting go undoes nothing; off does */
  reset(); W(0x500000)=7; list(1,"81500002 0063"); frame(); vi(); list(1,"89500002 0063"); frame(); CK(W(0x500000)==0x63); vi(); list(0); frame(); CK(W(0x500000)==7);
  /* two codes on one address, two cheats, one off */
  reset(); W(0x600000)=0xAABBCCDD; list(2,"80600001 0011","81600002 2233"); frame(); vi(); vi(); CK(W(0x600000)==0xAA112233); list(1,"80600001 0011"); frame(); CK(W(0x600000)==0xAA11CCDD); vi(); list(0); frame(); CK(W(0x600000)==0xAABBCCDD);
  reset(); W(0x600000)=0xAABBCCDD; list(1,"81600002 1111 81600002 2222"); frame(); for(int i=0;i<4;i++) vi(); list(0); frame(); CK(W(0x600000)==0xAABBCCDD);
  /* a state made with the cheat on, loaded at once: the original isn't known, memory stays */
  reset(); W(0x100000)=0x3C013F40; list(1,"81100002 3F40"); frame(); vi(); list(0); frame(); CK(W(0x100000)==0x3C013F40);
  /* ... cheat on, an older state without it loads, off before the next VI */
  reset(); W(0x100000)=0x3C013FAA; list(1,"81100002 3F40"); frame(); vi(); W(0x100000)=0x3C013FBB; list(0); frame(); CK(W(0x100000)==0x3C013FBB);
  /* boot code, patch code (50), big list, all bytes of a word, every original back */
  reset(); W(0x700000)=0x01020304; list(1,"F1700002 9999"); frame(); cheat_apply_cheats(&C,R,ENTRY_BOOT); CK(W(0x700000)==0x01029999); vi(); list(0); frame(); CK(W(0x700000)==0x01020304);
  reset(); for(int i=0;i<0x4000;i++) W(0x100000+4*i)=0xC0000000+i; list(3,"5000FF02 0001 81100000 1000","5000FF04 0000 81102002 5555","5000FF01 0001 80104003 0001"); frame(); vi(); vi(); CK(cheat_words_count>256); list(0); frame(); int bad=0; for(int i=0;i<0x4000;i++) bad+=W(0x100000+4*i)!=0xC0000000u+i; CK(bad==0); CK(cheat_words_count==0);
  /* a hook: the jump goes back at once, the code it led to a second later; free memory and over old code alike */
  for(int k=0;k<2;k++){ reset(); W(0x27BD1C)=0x11111111; W(0x27BD20)=0x3C0142A0; W(0x27BD24)=0x44816000; for(int i=0;i<16;i++) W(0x7F0000+4*i)=k?0x8C000000+i:0;
    const char*H="8127BD20 081F 8127BD22 C000 8127BD24 0000 8127BD26 0000 817F0000 3C01 817F0002 1234 817F0004 0000 817F0006 0000 817F0008 0809 817F000A EF4A 817F000C 0000 817F000E 0001 817F0010 1000 817F0012 FFFF";
    list(1,H); frame(); vi(); CK(W(0x27BD20)==0x081FC000); CK(W(0x7F0000)==0x3C011234); list(0); one(); CK(W(0x27BD20)==0x3C0142A0&&W(0x27BD24)==0x44816000); CK(W(0x7F0000)==0x3C011234&&W(0x7F0008)==0x0809EF4A&&W(0x7F0010)==0x1000FFFF);
    for(int i=0;i<59;i++){one();vi();} CK(W(0x7F0000)==0x3C011234); for(int i=0;i<10;i++){one();vi();} for(int i=0;i<16;i++) CK(W(0x7F0000+4*i)==(k?0x8C000000u+i:0)); CK(cheat_words_count==0);
    /* on again before the second is over: stays, then off once more */
    list(1,H); one(); vi(); list(0); one(); vi(); for(int i=0;i<20;i++){one();vi();} list(1,H); one(); vi(); for(int i=0;i<100;i++){one();vi();} CK(W(0x7F0000)==0x3C011234&&W(0x27BD20)==0x081FC000); list(0); frame(); CK(W(0x27BD20)==0x3C0142A0&&W(0x7F0010)==(k?0x8C000004u:0));
    /* run-ahead: every other run is undone by a state */
    list(1,H); frame(); vi(); list(0); one(); vi(); static uint32_t sv[64]; for(int i=0;i<80;i++){ one(); vi(); memcpy(sv,&W(0x7F0000),256); one(); vi(); memcpy(&W(0x7F0000),sv,256);} CK(W(0x7F0000)==(k?0x8C000000u:0)); CK(W(0x7F0010)==(k?0x8C000004u:0)); }
  /* a no-op in real code is not free memory: back at once */
  reset(); W(0x100000)=0x0C040000; W(0x100004)=0; W(0x100008)=0x8FBF0014; list(1,"81100004 2404 81100006 0001"); frame(); vi(); list(0); one(); CK(W(0x100004)==0);
  /* random lists against a model: after everything is off, memory is what the game last wrote */
  srand(1); for(int t=0;t<30000;t++){ reset(); uint32_t g[8]; for(int i=0;i<8;i++) W(0x800+4*i)=g[i]=(rand()<<16)^rand();
    char L[4][400]; for(int s=0;s<6;s++){ int n=rand()%4; for(int c=0;c<n;c++){ L[c][0]=0; for(int k=0;k<1+rand()%6;k++){ unsigned a=0x800+rand()%32; int h=rand()&1; char b[40]; if(h)a&=~1u; sprintf(b,"%08X %04X ",(h?0x81000000u:0x80000000u)|a,rand()&(h?0xffff:0xff)); strcat(L[c],b);} }
      list(n,L[0],L[1],L[2],L[3]); frame(); for(int v=0;v<1+rand()%3;v++) { vi(); if(rand()%4==0){ int i=rand()%8; uint32_t o=W(0x800+4*i),x; do x=((uint32_t)rand()<<17)^(rand()<<6)^rand(); while(!((x^o)&0xff)||!((x^o)&0xff00)||!((x^o)&0xff0000)||!((x^o)&0xff000000)); W(0x800+4*i)=g[i]=x; } } }
    list(0); frame(); for(int i=0;i<8;i++) if(W(0x800+4*i)!=g[i]){ fails++; if(fails<6)printf("FAIL model t=%d word %d %08X want %08X\n",t,i,W(0x800+4*i),g[i]); } else ok++; }
  /* states. junk from a title screen, then a state made with the cheat on: with its list the game's own word, without one as it was */
  for(int k=0;k<3;k++){ reset(); W(0x100000)=0x3C013FAA; W(0x100004)=0x44810000; list(1,P); frame(); vi(); save(&S1); CK(S1.n==20+2*16);
    reset(); W(0x100000)=0x27BDFFE8; W(0x100004)=0x11223344; if(k!=2) list(1,P); frame(); vi(); if(k==1) bare(&S1); else load(&S1,1); one(); vi(); CK(k==2||(W(0x100000)==0x3C013F40&&W(0x100004)==0)); list(0); frame(); CK(W(0x100000)==(k==1?0x3C013F40:0x3C013FAA)&&W(0x100004)==(k==1?0:0x44810000)); }
  /* a state from another part of the game, cheat off before the next VI; one from before the cheat was turned on */
  reset(); W(0x100000)=0x3C013FAA; save(&S1); CK(S1.n==0); list(1,P); frame(); vi(); load(&S1,1); list(0); frame(); CK(W(0x100000)==0x3C013FAA); list(1,P); frame(); vi(); CK(W(0x100000)==0x3C013F40); list(0); frame(); CK(W(0x100000)==0x3C013FAA);
  /* one cheat off, the other on at the load */
  reset(); W(0x100000)=0x3C013FAA; W(0x200000)=5; list(2,P,"81200002 0063"); frame(); vi(); save(&S1); reset(); list(1,"81200002 0063"); frame(); vi(); load(&S1,1); one(); CK(W(0x100000)==0x3C013FAA&&W(0x200000)==0x63); vi(); list(0); frame(); CK(W(0x200000)==5);
  /* a state taken while the cheat's own code still waits to go back; and run-ahead across all of that second: nothing of the frames ahead stays */
  { const char*H="8127BD20 081F 8127BD22 C000 817F0000 3C01 817F0002 1234 817F0004 03E0 817F0006 0008";
    reset(); W(0x27BD20)=0x3C0142A0; list(1,H); frame(); vi(); list(0); one(); vi(); CK(W(0x27BD20)==0x3C0142A0&&W(0x7F0000)==0x3C011234); save(&S1); CK(S1.n>20); reset(); load(&S1,1); one(); CK(W(0x7F0000)==0x3C011234); frame(); CK(W(0x7F0000)==0&&W(0x7F0004)==0);
    for(int m=1;m<4;m++){ reset(); W(0x27BD20)=0x3C0142A0; list(1,H); frame(); vi(); list(0); for(int i=0;i<90;i++){ one(); vi(); save(&S2); for(int q=0;q<m;q++){ one(); if(q==0&&i%7==3) W(0x27BD20)=0x1234+i; vi(); } load(&S2,0); size_t was=S2.n; save(&S1); CK(S1.n==was&&!memcmp(S1.b,S2.b,was)&&!memcmp(S1.r,S2.r,sizeof S1.r)); } CK(W(0x7F0000)==0&&W(0x27BD20)==0x3C0142A0&&cheat_words_count==0); } }
  /* a reset empties it: a cheat dropped after it writes nothing (memory is 0 then, as a cheat's no-op is) */
  reset(); W(0x100000)=0x3C013FAA; W(0x100004)=0x44810000; list(1,P); frame(); vi(); cheat_originals_forget(); list(0); memset(ram,0,sizeof ram); for(int i=0;i<80;i++){one();vi();} for(int i=0;i<1<<21;i++) if(ram[i]){CK(!"written after a reset");break;}
  /* damaged, cut or made-up lists: refused, memory untouched */
  { reset(); for(int i=0;i<64;i++) W(0x100000+4*i)=0xC0000000+i; list(1,"5000FF04 0000 81100002 5555"); frame(); vi(); save(&S1); int took=0; size_t n=S1.n; CK(n>1000);
    for(size_t i=0;i<n*8;i++){ S2=S1; if(i%13&&i>400) continue; S2.b[i/8]^=1<<(i%8); reset(); load(&S2,1); took+=cheat_words_count!=0; one(); if(memcmp(ram,S1.r,sizeof S1.r)&&cheat_words_count==0) CK(!"wrote from a damaged list"); }
    CK(took==0); for(size_t c=1;c<n;c+=37){ reset(); memcpy(ram,S1.r,sizeof S1.r); joey64_cheat_originals_set(S1.b,c,1); CK(cheat_words_count==0); one(); CK(!memcmp(ram,S1.r,sizeof S1.r)); }
    /* right sum, wrong place, no mask, twice the same word, too many */
    for(int k=0;k<5;k++){ reset(); W(0x100000)=0x3C013FAA; W(0x100004)=0x44810000; list(1,P); frame(); vi(); save(&S1); unsigned*h=(unsigned*)S1.b; if(k==1)h[5]=0x200000; if(k==2)h[6]=0; if(k==3) for(int i=0;i<4;i++) h[9+i]=h[5+i]; if(k==4)h[2]=0x10000005; unsigned x=cheat_kept_sum(h[2],h[3]); for(int i=0;i<8;i++) x=cheat_kept_sum(x,h[5+i]); h[4]=x; reset(); load(&S1,1); if(cheat_words_count!=(k==0?2:0)) printf("k=%d count %zu size %zu %08X %08X\n",k,cheat_words_count,S1.n,h[5],h[6]); CK(cheat_words_count==(k==0?2:0)); } }
  /* the random lists again, with states kept and loaded at any time: after everything is off, memory is what the game had in that state and wrote since */
  { static uint32_t gs[4][8]; static struct { uint32_t r[8]; unsigned char b[1024]; size_t n; int on; } K[4]; srand(7);
    for(int t=0;t<20000;t++){ reset(); uint32_t g[8]; for(int i=0;i<8;i++) W(0x800+4*i)=g[i]=((uint32_t)rand()<<17)^(rand()<<6)^rand(); for(int i=0;i<4;i++) K[i].on=0;
      char L[4][400]; for(int s=0;s<8;s++){ int n=rand()%4; for(int c=0;c<n;c++){ L[c][0]=0; for(int k=0;k<1+rand()%6;k++){ unsigned a=0x800+rand()%32; int h=rand()&1; char b[40]; if(h)a&=~1u; sprintf(b,"%08X %04X ",(h?0x81000000u:0x80000000u)|a,rand()&(h?0xffff:0xff)); strcat(L[c],b);} }
        if(rand()%3) { list(n,L[0],L[1],L[2],L[3]); if(rand()%4) one(); }
        for(int v=0;v<1+rand()%3;v++){ one(); vi(); if(rand()%4==0){ int i=rand()%8; uint32_t o=W(0x800+4*i),x; do x=((uint32_t)rand()<<17)^(rand()<<6)^rand(); while(!((x^o)&0xff)||!((x^o)&0xff00)||!((x^o)&0xff0000)||!((x^o)&0xff000000)); W(0x800+4*i)=g[i]=x; if(rand()&1) { one(); vi(); } }
          int q=rand()%4; if(rand()%4==0){ memcpy(K[q].r,&W(0x800),32); memcpy(gs[q],g,32); K[q].n=joey64_cheat_originals(K[q].b,1024); K[q].on=1; }
          else if(rand()%4==0&&K[q].on){ memcpy(&W(0x800),K[q].r,32); memcpy(g,gs[q],32); joey64_cheat_originals_set(K[q].b,K[q].n,1); } } }
      list(0); frame(); for(int i=0;i<8;i++) if(W(0x800+4*i)!=g[i]){ fails++; if(fails<6)printf("FAIL states t=%d word %d %08X want %08X\n",t,i,W(0x800+4*i),g[i]); } else ok++; } }
  /* how long the list takes, 4000 words */
  { reset(); for(int i=0;i<4000;i++) W(0x100000+4*i)=0xC0000000+i; list(16,"5000FF04 0000 81100002 5555","5000FF04 0000 811003FE 5555","5000FF04 0000 811007FA 5555","5000FF04 0000 81100BF6 5555","5000FF04 0000 81100FF2 5555","5000FF04 0000 811013EE 5555","5000FF04 0000 811017EA 5555","5000FF04 0000 81101BE6 5555","5000FF04 0000 81101FE2 5555","5000FF04 0000 811023DE 5555","5000FF04 0000 811027DA 5555","5000FF04 0000 81102BD6 5555","5000FF04 0000 81102FD2 5555","5000FF04 0000 811033CE 5555","5000FF04 0000 811037CA 5555","5000FF04 0000 81103BC6 5555"); frame(); vi();
    clock_t a=clock(); for(int i=0;i<1000;i++) S1.n=joey64_cheat_originals(S1.b,sizeof S1.b); clock_t b=clock(); for(int i=0;i<1000;i++) joey64_cheat_originals_set(S1.b,S1.n,0); clock_t c=clock(); printf("%zu words, %zu bytes: taken in %.0f us, put back in %.0f us\n",cheat_words_count,S1.n,1e3*(b-a)/CLOCKS_PER_SEC,1e3*(c-b)/CLOCKS_PER_SEC); }
  printf("%d ok, %d failed\n",ok,fails); return fails!=0; }
