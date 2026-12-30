/* test-only: virtual pad from pad.txt + frame-time log. Not in the shipped DLL. */
static void dhook(void**s,void*fn,void**old){DWORD o;if(*s==fn)return;VirtualProtect(s,8,PAGE_READWRITE,&o);*old=*s;*s=fn;VirtualProtect(s,8,o,&o);}
typedef HRESULT(STDMETHODCALLTYPE*PP)(void*,UINT,UINT);static PP oP;static FILE*DL;
static HRESULT STDMETHODCALLTYPE hP(void*s,UINT a,UINT b){static LARGE_INTEGER q,p;static double mx,sum;static int n;LARGE_INTEGER t;if(!q.QuadPart)QueryPerformanceFrequency(&q);HRESULT h=oP(s,a,b);QueryPerformanceCounter(&t);double d=p.QuadPart?(t.QuadPart-p.QuadPart)*1000.0/q.QuadPart:0;p=t;sum+=d;n++;if(d>mx)mx=d;if(sum>=1000){fprintf(DL,"fps %.1f avg %.2fms max %.1fms\n",n*1000/sum,sum/n,mx);fflush(DL);sum=mx=0;n=0;}return h;}
typedef HRESULT(WINAPI*CF2)(UINT,REFIID,void**);static CF2 oCF;typedef HRESULT(STDMETHODCALLTYPE*CSH)(void*,void*,HWND,const void*,const void*,void*,void**);static CSH oSH;
static HRESULT STDMETHODCALLTYPE hSH(void*f,void*q,HWND w,const void*a,const void*b,void*c,void**o){HRESULT h=oSH(f,q,w,a,b,c,o);if(h==S_OK){void**v=*(void***)*o;dhook(&v[8],hP,(void**)&oP);}return h;}
static HRESULT WINAPI hCF(UINT f,REFIID i,void**o){HRESULT h=oCF(f,i,o);if(h==S_OK){void**v=*(void***)*o;dhook(&v[15],hSH,(void**)&oSH);}return h;}
typedef struct{DWORD pkt;WORD btn;BYTE lt,rt;SHORT lx,ly,rx,ry;}XS;
static DWORD WINAPI xGet(DWORD i,XS*s){static XS cc[2];static DWORD ll[2];memset(s,0,sizeof*s);if(i>1||(i&&GetFileAttributesA("pad2.txt")==INVALID_FILE_ATTRIBUTES))return 1167;
#define c cc[i]
#define last ll[i]
DWORD t=GetTickCount();if(t-last>15){last=t;FILE*f=fopen(i?"pad2.txt":"pad.txt","r");if(f){unsigned b=0;int a[6]={0};if(fscanf(f,"%x %d %d %d %d %d %d",&b,a,a+1,a+2,a+3,a+4,a+5)>=1){XS n={c.pkt,b,a[4],a[5],a[0],a[1],a[2],a[3]};if(memcmp(&n,&c,sizeof n)){n.pkt++;c=n;}}fclose(f);}}*s=c;return 0;}
#undef c
#undef last
static DWORD WINAPI xSet(DWORD i,void*v){return i>1?1167:0;}
static DWORD WINAPI xCap(DWORD i,DWORD f,void*c){if(i>1||(i&&GetFileAttributesA("pad2.txt")==INVALID_FILE_ATTRIBUTES))return 1167;memset(c,0,20);((BYTE*)c)[0]=1;((BYTE*)c)[1]=1;((WORD*)c)[2]=0xf3ff;((BYTE*)c)[6]=255;((BYTE*)c)[7]=255;for(int k=4;k<8;k++)((SHORT*)c)[k]=32767;return 0;}
static void dev_init(void){DL=fopen("dev.log","w");BYTE*b=(BYTE*)GetModuleHandleA(0);IMAGE_NT_HEADERS*n=(void*)(b+((IMAGE_DOS_HEADER*)b)->e_lfanew);IMAGE_IMPORT_DESCRIPTOR*d=(void*)(b+n->OptionalHeader.DataDirectory[1].VirtualAddress);for(;d->Name;d++){const char*nm=(char*)b+d->Name;UINT64*t=(void*)(b+d->OriginalFirstThunk);void**f=(void*)(b+d->FirstThunk);void*x;for(;*t;t++,f++){if(!_stricmp(nm,"XINPUT1_4.dll")){int o=*t&0xffff;dhook(f,o==2?(void*)xGet:o==3?(void*)xSet:(void*)xCap,&x);}else if(!_stricmp(nm,"dxgi.dll"))dhook(f,hCF,(void**)&oCF);}}}
