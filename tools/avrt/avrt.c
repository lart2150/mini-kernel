/* avrt: talk to the Mini's crypto chip (U5) on /dev/ttyS1 and time it. Freestanding MIPS o32, 2026-12-26.
 * Only sends commands TiVo's own software sends: % N V A B H R, LF, ACK. Never K G P S W or lower-case writers.
 * usage: avrt id | avrt unlock FRAMES(raw: A,B,H encoded frames, each preceded by u16le length) DELAY_US [REPEAT_POLL_US]
 */
typedef unsigned char u8; typedef unsigned int u32; typedef long long s64;
static long sc(long n,long a,long b,long c,long d){register long v0 asm("$2")=n;register long a0 asm("$4")=a;register long a1 asm("$5")=b;register long a2 asm("$6")=c;register long a3 asm("$7")=d;
 asm volatile("syscall":"+r"(v0),"+r"(a3):"r"(a0),"r"(a1),"r"(a2):"$1","$3","$8","$9","$10","$11","$12","$13","$14","$15","$24","$25","hi","lo","memory");return a3?-v0:v0;}
#define NR(x) (4000+x)
static long xread(int f,void*b,long n){return sc(NR(3),f,(long)b,n,0);} static long xwrite(int f,const void*b,long n){return sc(NR(4),f,(long)b,n,0);}
static long xopen(const char*p,int fl){return sc(NR(5),(long)p,fl,0,0);} static long xioctl(int f,long c,void*a){return sc(NR(54),f,c,(long)a,0);}
static void die(int c){sc(NR(1),c,0,0,0);for(;;);}
static s64 now(void){int t[2];sc(NR(263),1,(long)t,0,0);return (s64)t[0]*1000000+(u32)t[1]/1000u;}
static void ps(const char*s){int n=0;while(s[n])n++;xwrite(1,s,n);} static void pd(long v){char b[14];int i=13;b[13]=0;int ng=v<0;if(ng)v=-v;do b[--i]='0'+(u32)v%10u;while((v=(u32)v/10u));if(ng)b[--i]='-';ps(b+i);}
static void px(u8 v){char b[3]={"0123456789abcdef"[v>>4],"0123456789abcdef"[v&15],0};ps(b);}
static int tty=-1,gp=-1; static int g[2]={1,0};
static void rst(int hold){g[0]=1;xioctl(gp,hold?0x4702:0x4701,g);}
static void slp(int us){int t[2]={us/1000000,(us%1000000)*1000};sc(NR(166),(long)t,0,0,0);}
static void bail(const char*m){ps("ABORT: ");ps(m);ps("\n");rst(1);die(1);}
static u8 rb[4096];static s64 rt[4096];static int rh,rl; /* received, echo removed */
static u8 eq[4096];static int eh,el;
static void pump(void){u8 b[64];long n=xread(tty,b,64);s64 t=now();long i;for(i=0;i<n;i++){if(eh<el&&eq[eh]==b[i]){eh++;continue;}if(rl<4096){rb[rl]=b[i];rt[rl++]=t;}}}
static s64 snd(const u8*p,int n){int i;for(i=0;i<n;i++)eq[el++]=p[i];s64 t=now();if(xwrite(tty,p,n)!=n)bail("write");return t;}
static int get(int tmo){s64 e=now()+tmo;while(rh==rl){pump();if(rh==rl){if(now()>e)return -1;slp(200);}}return rb[rh++];}
static void want(int c,int tmo,const char*m){int k,n=0;for(;;){k=get(tmo);if(k==c)return;if(k<0||++n>40)bail(m);}}
static int frame(u8*o){int n=0,k,e=0;want(1,1000000,"no frame start");for(;;){k=get(300000);if(k<0)bail("frame cut");if(e){o[n++]=k-32;e=0;}else if(k==16)e=1;else if(k==4)break;else o[n++]=k;if(n>300)bail("frame long");}slp(300);return n;}
static u8 fb[2048];
int cmain(int ac,char**av){u8 f[320];int i,n;u32 T[14];
 gp=xopen("/tivo/dev/gpio",2);tty=xopen("/tivo/dev/ttyS1",2|0x80|0x800);if(gp<0||tty<0){ps("open failed\n");return 1;}
 g[0]=1;g[1]=0;for(i=0;i<14;i++)T[i]=0;xioctl(tty,0x540d,T);T[0]=T[1]=T[3]=0;T[2]=13|0x30|0x40|0x80|0x800;((u8*)T)[17+4]=0;((u8*)T)[17+5]=0;if(xioctl(tty,0x540e,T)<0)bail("termios");xioctl(tty,0x5407,(void*)2);
 rst(1);slp(20000);pump();rh=rl=eh=el=0;s64 r0=now();rst(0);want('.',500000,"no prompt after reset");ps("prompt ");pd((long)(rt[rh-1]-r0));ps(" us after reset\n");
 snd((u8*)"%",1);want('!',300000,"no ! after %");
 if(av[1][0]=='i'){snd((u8*)"N",1);want('>',300000,"N");for(i=0;i<2;i++){n=frame(f);ps(i?"id ":"tsn ");for(int j=3;j<n-5;j++){if(i)px(f[j]);else{char c[2]={f[j],0};ps(c);}}ps("\n");snd((u8*)"\6",1);}
  rst(1);return 0;}
 int fd=xopen(av[2],0),L=xread(fd,fb,2048);int d=0;for(char*p=av[3];*p;p++)d=d*10+*p-'0';if(L<200)bail("frames");
 u8*p=fb;for(i=0;i<2;i++){u8 c="AB"[i];snd(&c,1);want(':',300000,"no : ");int m=p[0]|p[1]<<8;p+=2;snd(p,m);p+=m;want(6,600000,"no ACK");want('!',100000,"no !");s64 a=now();
  s64 e=a+d;while(now()<e){if(e-now()>3000)slp(1000);}
  if(ac>4){int P=0;for(char*q=av[4];*q;q++)P=P*10+*q-'0';int ex=0,nl=0;s64 td=0,lim=now()+9000000,f0=0;
   for(int done=0;!done;){s64 l=snd((u8*)"\n",1);nl++;if(nl==1)f0=l;s64 w=now()+P;for(;;){pump();while(rh<rl){int k=rb[rh++];if(k=='.'){td=rt[rh-1];done=1;break;}ex++;}if(done||now()>w)break;slp(500);}if(now()>lim)bail("no . within 9 s");}
   char cc[2]={c,0};ps(cc);ps(" done (. seen) ");pd((long)(td-a));ps(" us after !, first LF at ");pd((long)(f0-a));ps(", LFs sent ");pd(nl);ps(", other bytes ");pd(ex);ps("\n");continue;}
  int q=rl;pump();int extra=rl-rh;s64 l=snd((u8*)"\n",1);int k=get(6000000);s64 t=rt[rh-1];char cc[2]={c,0};ps(cc);ps(" LF at ");pd((long)(l-a));ps(" us after !, unasked bytes ");pd(extra);ps(", reply ");if(k<0)ps("none");else{px(k);ps(" after ");pd((long)(t-l));ps(" us");}ps("\n");(void)q;if(k!='.')want('.',6000000,"no . after LF");}
 snd((u8*)"R",1);want('!',300000,"R1");snd((u8*)"H",1);want(':',300000,"H");i=p[0]|p[1]<<8;p+=2;snd(p,i);want(6,400000,"H ack");want('!',100000,"H !");slp(100000);snd((u8*)"R",1);want('>',400000,"R2");n=frame(f);snd((u8*)"\6",1);
 u32 h=2166136261u;for(i=3;i<n-5;i++)h=(h^f[i])*16777619u;ps("answer ");pd(n-8);ps(" bytes, fnv ");for(i=3;i>=0;i--)px(h>>(8*i));ps("\n");slp(20000);rst(1);return 0;}
asm(".globl __start\n.ent __start\n__start:\n.set noreorder\nmove $a1,$sp\nlw $a0,0($sp)\naddiu $a1,$a1,4\nli $t0,-8\nand $sp,$sp,$t0\naddiu $sp,$sp,-32\nla $t9,go\njalr $t9\nnop\n.set reorder\n.end __start");
void go(int c,char**v){int r=c>1?cmain(c,v):2;die(r);}
