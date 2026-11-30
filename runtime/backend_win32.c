/* SwitchRecomp - Copyright 2026 MZ Labs
   Licensed under the Apache License 2.0. See LICENSE.txt and NOTICE.txt;
   any copy or derived work must keep the credit to SwitchRecomp by MZ Labs. */
/* win32 backend: window, WGL, keyboard, XInput.
   F1 menu  F2 FPS counter  F3 screenshot  F4 fps limit  F11 fullscreen
   The same window first shows the Play screen / setup (beyond_ui/fe.cpp, Direct3D 11, no pixel format), then the game. */
#include "rt.h"
#include <math.h>
#include <ctype.h>
#include "pad_remap.h"
#include <windows.h>
#include <mmsystem.h>  /* timeBeginPeriod (windows.h leaves it out with WIN32_LEAN_AND_MEAN) */

/* Laptops with two GPUs: these exports ask the NVIDIA and AMD drivers for the dedicated one. Without them a laptop with
   an RTX 3050 ran the game on its Intel UHD graphics: shaders built very slowly and Intel's OpenGL driver crashed while
   compiling one (issue 32, 2026-11-23) */
__declspec(dllexport) DWORD NvOptimusEnablement = 1;
__declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;

static HWND g_hwnd; static HDC g_hdc, g_wdc[8]; static HGLRC g_ctx, g_wctx[8]; static int g_nwctx; static volatile int g_wnext;
/* shader compile threads (gpu_gl.c worker_start): NVIDIA's Windows driver has no GL_KHR_parallel_shader_compile and
   compiles GLSL on the thread that asks, so each thread gets its own context sharing the game's, as on Linux
   (backend_x11.c). One context left new areas compiling hundreds of shaders at their first draw. [Performance] shader_threads */
int g_opt_shader_threads;
static HWND g_glwnd; static int g_want_vk;   /* renderer=vulkan: GL renders on the hidden g_glwnd, Vulkan presents on g_hwnd */
static volatile int g_ww=1280, g_wh=720; static u64 keys_down[4],keys_tapped;static int test_tap_sample; static int g_fullscreen=0, g_want_fs=1;
static WINDOWPLACEMENT g_wp={sizeof(WINDOWPLACEMENT)};
static int g_seconds=0; static char g_shot[1024]; static u64 g_start; static volatile int g_shot_req;
static char g_script[8192];
static HANDLE g_ready;
static volatile int g_fe_mode;   /* the front end owns the window (its messages go to fe_wndproc) */
static HANDLE g_fe_done, g_video_go; static int g_fe_result, g_win_started;
static HWND g_fe_hwnd;
/* mouse free aim: raw movement since the last poll (WM_INPUT, any thread adds, the input thread takes), and the buttons
   held (1 left, 2 right, 4 middle, 8 back, 16 forward) */
static volatile LONG g_mdx, g_mdy, g_mbtn;   /* the front end's window, retired at Play (its messages go to DefWindowProc) */
#define PAD_HOME (1ull<<30)   /* Home / Guide / PS: physical only, opens the in-game menu, never reaches the game */
extern int g_opt_fps;

static int g_ls_mode=0; static char g_ls_path[1024];

extern void discord_ini(const char* k, const char* v); extern void discord_start(void);   /* discord_win32.c */
static void bind_ini(const char* k, const char* v);
void backend_ini(const char* k, const char* v){
  discord_ini(k,v);
  if(!strncmp(k,"bind_",5)) bind_ini(k,v);   /* keyboard and mouse bindings */
  else if(!strcmp(k,"fullscreen")) g_want_fs=atoi(v);
  else if(!strcmp(k,"lossless_scaling")) g_ls_mode=atoi(v);
  else if(!strcmp(k,"lossless_path")) strncpy(g_ls_path,v,1023);
  else if(!strcmp(k,"seconds")) g_seconds=atoi(v);
  else if(!strcmp(k,"shot")) strncpy(g_shot,v,1023);
  else if(!strcmp(k,"script")) {strncpy(g_script,v,sizeof g_script-1);g_script[sizeof g_script-1]=0;}
  else if(!strcmp(k,"renderer")){ if(getenv("SWR_RENDERER")) v=getenv("SWR_RENDERER");   /* test boots: the renderer without editing the ini */
    /* Radeon RX cards (RX 7800 XT, RX 9070 XT, 2026-11 reports): AMD's OpenGL driver crashes on a thread of its own a
       few seconds after boot (atio6axx.dll, invalid memory access), with OpenGL and Vulkan output alike, while native
       Vulkan ran the same card for minutes without trouble. They use native Vulkan; integrated Radeon graphics (Legion
       Go and other APUs) run OpenGL and stay on it. SWR_AMD_OPENGL=1 keeps OpenGL */
    if(!getenv("SWR_RENDERER") && !getenv("SWR_AMD_OPENGL") && (!strcmp(v,"opengl") || !strcmp(v,"vulkan"))){
      DISPLAY_DEVICEA dd; memset(&dd,0,sizeof dd); dd.cb=sizeof dd; int rx=0;
      for(DWORD i=0; EnumDisplayDevicesA(NULL,i,&dd,0); i++){ if((dd.StateFlags&DISPLAY_DEVICE_PRIMARY_DEVICE) && (strstr(dd.DeviceString,"Radeon RX") || strstr(dd.DeviceString,"Radeon(TM) RX") || strstr(dd.DeviceString,"Radeon PRO") || strstr(dd.DeviceString,"Radeon Pro"))) rx=1;   /* Radeon PRO: the same driver */ memset(&dd,0,sizeof dd); dd.cb=sizeof dd; }
      if(getenv("SWR_TEST_RADEON_RX")) rx=1;   /* automated test of this switch on a PC without one */
      if(rx){ LOG("renderer: %s on a Radeon RX card: AMD's OpenGL driver crashes there, so native Vulkan is used (SWR_AMD_OPENGL=1 keeps OpenGL)\n",v); v="vulkan_native"; } }
    g_want_vk= !strcmp(v,"vulkan"); extern void snxvk_ini(const char*); snxvk_ini(v); }   /* vulkan_native: snxvk_glue.c */
}

/* Esc while the game waits for its shaders at boot (main.c vi_show_buffer): only with the game's window in front */
int backend_prep_skip(void){ return g_hwnd && GetForegroundWindow()==g_hwnd && (GetAsyncKeyState(VK_ESCAPE)&0x8000); }
/* a status after the window title (shader pre-build progress); NULL restores the title */
static void backend_status_win(const char* s){ if(!g_hwnd) return; char* c=NULL; if(s){ size_t n=strlen(s)+1; c=malloc(n); if(!c) return; memcpy(c,s,n); }
  if(!PostMessageA(g_hwnd,WM_APP+10,0,(LPARAM)c)) free(c); }
void backend_ff_status(int on, int speed){ if(g_hwnd) PostMessageA(g_hwnd,WM_APP+9,(WPARAM)on,(LPARAM)speed); }
int video_has_gl(void){ return 1; }

void win_fatal_box(const char* msg){ if(getenv("SWR_CRASH_TEST")) return;   /* plat_crash_test: logged, no box to click */
  MessageBoxA(g_hwnd,msg,"Metroid Prime 4 Beyond",MB_OK|MB_ICONERROR); }

/* ---------------------------------------------------------------- XInput, loaded dynamically */
typedef struct { WORD wButtons; BYTE bLeftTrigger, bRightTrigger; SHORT sThumbLX, sThumbLY, sThumbRX, sThumbRY; } XGP;
typedef struct { DWORD dwPacketNumber; XGP Gamepad; } XST;
typedef DWORD (WINAPI *XGetState)(DWORD, XST*);
static XGetState xget, xget_ex;   /* xget_ex: XInputGetStateEx (ordinal 100), the same plus the Guide button 0x0400 */
typedef struct { WORD wLeftMotorSpeed, wRightMotorSpeed; } XVIB;
typedef DWORD (WINAPI *XSetState)(DWORD, XVIB*);
static XSetState xset; static int g_xpad=-1;   /* the XInput pad input last came from: rumble goes there */

static void xinput_load(void){
  static int done; if(done) return; done=1;   /* also called early by backend_pad_family */
  const char* dl[]={"xinput1_4.dll","xinput1_3.dll","xinput9_1_0.dll"};
  for(int i=0;i<3 && !xget;i++){ HMODULE h=LoadLibraryA(dl[i]); if(h){ xget=(XGetState)GetProcAddress(h,"XInputGetState"); xset=(XSetState)GetProcAddress(h,"XInputSetState"); if(i<2) xget_ex=(XGetState)GetProcAddress(h,(LPCSTR)(size_t)100); } }
  if(xset){ extern void xinput_rumble_off(void); atexit(xinput_rumble_off); }
}
void xinput_rumble_off(void){ if(xset){ XVIB v={0,0}; for(DWORD i=0;i<4;i++) xset(i,&v); } }   /* a motor left on would keep going after exit */

/* ---------------------------------------------------------------- SDL2 game controllers, loaded dynamically
   SDL2.dll next to the game (or on PATH) adds every controller SDL knows over USB and Bluetooth:
   Switch Pro / Joy-Con pair, DualShock 4, DualSense, 8BitDo, Xbox. Buttons map by position like
   XInput (Switch A = right face button), using SDL's positional layout for Nintendo pads.
   [Input] controller_api: auto (SDL when available, else XInput), sdl, xinput. */
typedef void* SDLGC;
static int (*sdl_init)(unsigned); static int (*sdl_sethint)(const char*,const char*);
static int (*sdl_numjoy)(void); static int (*sdl_isgc)(int); static SDLGC (*sdl_gcopen)(int);
static int (*sdl_gcattached)(SDLGC); static void (*sdl_gcclose)(SDLGC); static const char* (*sdl_gcname)(SDLGC);
static unsigned char (*sdl_gcbutton)(SDLGC,int); static short (*sdl_gcaxis)(SDLGC,int); static void (*sdl_gcupdate)(void);
static void (*sdl_pump)(void);
static int (*sdl_gcrumble)(SDLGC,unsigned short,unsigned short,unsigned);
static int sdl_ok; static SDLGC sdl_pad[8]; static int sdl_npad; static u64 sdl_rescan;
static int (*sdl_gctype)(int);   /* SDL_GameControllerTypeForIndex, SDL 2.0.12+ (optional) */
static int (*sdl_gcfinger)(SDLGC,int,int,unsigned char*,float*,float*,float*);   /* SDL_GameControllerGetTouchpadFinger, SDL 2.0.14+ (optional) */
/* motion (SDL 2.0.14+, optional): SDL_GameControllerHasSensor / SetSensorEnabled / GetSensorData; 1 accel, 2 gyro */
static int (*sdl_gchassensor)(SDLGC,int); static int (*sdl_gcsetsensor)(SDLGC,int,int); static int (*sdl_gcsensor)(SDLGC,int,float*,int);
static void sdl_load(void){
  static int done; if(done) return; done=1;   /* also called early by backend_pad_family */
  extern int g_opt_ctrl_api; if(g_opt_ctrl_api==2) return;
  extern char g_exedir[]; char p[1200]; snprintf(p,sizeof p,"%sSDL2.dll",g_exedir);
  HMODULE h=LoadLibraryA(p); if(!h) h=LoadLibraryA("SDL2.dll");
  if(!h){ if(g_opt_ctrl_api==1) LOG("input: controller_api=sdl but SDL2.dll was not found next to the game\n"); return; }
#define SDLF(v,n) *(FARPROC*)&v=GetProcAddress(h,n); if(!v){ LOG("input: SDL2.dll lacks %s, using XInput\n",n); return; }
  SDLF(sdl_init,"SDL_Init") SDLF(sdl_sethint,"SDL_SetHint") SDLF(sdl_numjoy,"SDL_NumJoysticks") SDLF(sdl_isgc,"SDL_IsGameController")
  SDLF(sdl_gcopen,"SDL_GameControllerOpen") SDLF(sdl_gcattached,"SDL_GameControllerGetAttached") SDLF(sdl_gcclose,"SDL_GameControllerClose")
  SDLF(sdl_gcname,"SDL_GameControllerName") SDLF(sdl_gcbutton,"SDL_GameControllerGetButton") SDLF(sdl_gcaxis,"SDL_GameControllerGetAxis")
  SDLF(sdl_gcupdate,"SDL_GameControllerUpdate") SDLF(sdl_pump,"SDL_PumpEvents")
#undef SDLF
  *(FARPROC*)&sdl_gcrumble=GetProcAddress(h,"SDL_GameControllerRumble");
  *(FARPROC*)&sdl_gcfinger=GetProcAddress(h,"SDL_GameControllerGetTouchpadFinger");   /* touchpad slide up: FPS counter */
  *(FARPROC*)&sdl_gchassensor=GetProcAddress(h,"SDL_GameControllerHasSensor");
  *(FARPROC*)&sdl_gcsetsensor=GetProcAddress(h,"SDL_GameControllerSetSensorEnabled");
  *(FARPROC*)&sdl_gcsensor=GetProcAddress(h,"SDL_GameControllerGetSensorData");
  *(FARPROC*)&sdl_gctype=GetProcAddress(h,"SDL_GameControllerTypeForIndex");   /* SDL 2.0.9+; optional: no rumble without it */
  sdl_sethint("SDL_GAMECONTROLLER_USE_BUTTON_LABELS","0");   /* positions, not printed labels */
  sdl_sethint("SDL_JOYSTICK_HIDAPI_PS4","1"); sdl_sethint("SDL_JOYSTICK_HIDAPI_PS5","1");
  /* PlayStation pads only rumble in SDL's "enhanced" reports, which are off by default over Bluetooth: without these a
     DualShock 4 or DualSense never rumbled (issue 22) */
  sdl_sethint("SDL_JOYSTICK_HIDAPI_PS4_RUMBLE","1"); sdl_sethint("SDL_JOYSTICK_HIDAPI_PS5_RUMBLE","1");
  sdl_sethint("SDL_JOYSTICK_HIDAPI_SWITCH","1"); sdl_sethint("SDL_JOYSTICK_HIDAPI_JOY_CONS","1"); sdl_sethint("SDL_JOYSTICK_HIDAPI_COMBINE_JOY_CONS","1");
  sdl_sethint("SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS","1");
  /* We poll from the game's input thread, not the thread that started SDL, and pump events only once a second.
     RawInput (SDL's default for XInput pads) only updates through window messages, so it would see no presses:
     use the XInput backend for those pads and let SDL service device messages on its own thread. */
  sdl_sethint("SDL_JOYSTICK_RAWINPUT","0"); sdl_sethint("SDL_JOYSTICK_THREAD","1");
  /* DirectInput asks every input device for its name; one that never answers (a broken virtual gamepad driver,
     2026-11-20) froze startup. XInput and SDL's own drivers cover Xbox, PlayStation and Switch pads;
     SWR_DIRECTINPUT=1 brings DirectInput back for older generic pads */
  if(!getenv("SWR_DIRECTINPUT")) sdl_sethint("SDL_DIRECTINPUT_ENABLED","0");
  if(sdl_init(0x00002000u|0x00000200u)!=0){ LOG("input: SDL2 could not start, using XInput\n"); return; }   /* GAMECONTROLLER|JOYSTICK */
  sdl_ok=1; LOG("input: SDL2 controllers active (XInput pads also read)\n"); }
/* the kind of controller player 1 has, for the button icons (svc_fs.c), asked before the window and the input thread
   exist: 1 Xbox (or any other), 2 DualShock 4, 3 DualSense, 4 Switch controllers, 0 none */
static int sdl_family(int i){
  int t= sdl_gctype? sdl_gctype(i) : 0;   /* SDL_GameControllerType: 1/2 Xbox, 3 PS3, 4 PS4, 5 Switch Pro, 7 PS5, 11-13 Joy-Con */
  return t==4||t==3? 2 : t==7? 3 : t==5||t==11||t==12||t==13? 4 : 1; }
int backend_pad_family(void){
  extern int g_opt_ctrl_index; sdl_load(); xinput_load();
  if(sdl_ok){ sdl_pump(); int n=sdl_numjoy(), k=0;
    for(int j=0;j<n;j++) if(sdl_isgc(j)){ k++; if(g_opt_ctrl_index<=0 || k==g_opt_ctrl_index) return sdl_family(j); } }
  if(xget){ for(DWORD i=0;i<4;i++){ XST s; if(xget(i,&s)==0) return 1; } }
  return 0; }
static void sdl_scan(void){
  for(int i=0;i<sdl_npad;) if(!sdl_gcattached(sdl_pad[i])){ LOG("input: controller disconnected: %s\n",sdl_gcname(sdl_pad[i])? sdl_gcname(sdl_pad[i]) : "?"); sdl_gcclose(sdl_pad[i]); sdl_pad[i]=sdl_pad[--sdl_npad]; } else i++;
  int n=sdl_numjoy();
  for(int j=0;j<n && sdl_npad<8;j++){ if(!sdl_isgc(j)) continue; SDLGC g=sdl_gcopen(j); if(!g) continue;
    int have=0; for(int i=0;i<sdl_npad;i++) if(sdl_pad[i]==g) have=1;
    if(have) sdl_gcclose(g);   /* Open on an open pad only adds a reference */
    else { sdl_pad[sdl_npad++]=g; LOG("input: controller %d connected: %s\n",sdl_npad,sdl_gcname(g)? sdl_gcname(g) : "?"); } } }
/* F5 (and the DualSense touchpad click): thread states, then the render-target dump and the next frame's trace */
static void capture_hotkey(void){ extern void gpu_gl_dump_rts(void); extern void kernel_dump_threads(void); extern __thread FILE* g_log_redirect;
  CreateDirectoryA("captures",NULL); FILE* f=fopen("captures/threads.txt","w");   /* written next to the trace */
  if(f){ g_log_redirect=f; kernel_dump_threads(); g_log_redirect=NULL; fclose(f); }
  kernel_dump_threads(); gpu_gl_dump_rts(); }
/* returns 1 when SDL handled input this frame */
static int sdl_poll(u64* b, i32* lx, i32* ly, i32* rx, i32* ry){
  if(!sdl_ok) return 0;
  u64 now=plat_ns(); if(now-sdl_rescan>1000000000ull){ sdl_rescan=now; sdl_pump(); sdl_scan(); }
  sdl_gcupdate();
  extern int g_opt_ctrl_index, g_opt_deadzone;
  int first= g_opt_ctrl_index>0? g_opt_ctrl_index-1 : 0, last= g_opt_ctrl_index>0? g_opt_ctrl_index : sdl_npad;
  for(int i=first;i<last && i<sdl_npad;i++){ SDLGC g=sdl_pad[i];
    /* SDL: 0 A(south) 1 B(east) 2 X(west) 3 Y(north) 4 back 5 guide 6 start 7 lstick 8 rstick 9 lb 10 rb 11 up 12 down 13 left 14 right */
    if(sdl_gcbutton(g,1)) *b|=1<<0; if(sdl_gcbutton(g,0)) *b|=1<<1; if(sdl_gcbutton(g,3)) *b|=1<<2; if(sdl_gcbutton(g,2)) *b|=1<<3;
    if(sdl_gcbutton(g,7)) *b|=1<<4; if(sdl_gcbutton(g,8)) *b|=1<<5; if(sdl_gcbutton(g,9)) *b|=1<<6; if(sdl_gcbutton(g,10)) *b|=1<<7;
    if(sdl_gcaxis(g,4)>8000) *b|=1<<8; if(sdl_gcaxis(g,5)>8000) *b|=1<<9;
    if(sdl_gcbutton(g,6)) *b|=1<<10; if(sdl_gcbutton(g,4)) *b|=1<<11; if(sdl_gcbutton(g,5)) *b|=PAD_HOME;
    if(sdl_gcbutton(g,13)) *b|=1<<12; if(sdl_gcbutton(g,11)) *b|=1<<13; if(sdl_gcbutton(g,14)) *b|=1<<14; if(sdl_gcbutton(g,12)) *b|=1<<15;
    i32 ax=sdl_gcaxis(g,0), ay=-(i32)sdl_gcaxis(g,1), bx=sdl_gcaxis(g,2), by=-(i32)sdl_gcaxis(g,3);
    if(ay<-32767) ay=-32767; if(ay>32767) ay=32767; if(by<-32767) by=-32767; if(by>32767) by=32767;   /* SDL y is down-positive */
    int dzv=g_opt_deadzone; if(ax>-dzv && ax<dzv) ax=0; if(ay>-dzv && ay<dzv) ay=0; if(bx>-dzv && bx<dzv) bx=0; if(by>-dzv && by<dzv) by=0;
    if(!*lx && !*ly){ *lx=ax; *ly=ay; } if(!*rx && !*ry){ *rx=bx; *ry=by; } }
  { /* DualSense (and DualShock 4) touchpad click (SDL button 20, a button the Switch doesn't have): the F5 capture,
       once per press */
    static int tp_was; int tp=0; for(int i=first;i<last && i<sdl_npad;i++) if(sdl_gcbutton(sdl_pad[i],20)) tp=1;
    if(tp && !tp_was) capture_hotkey(); tp_was=tp;
    /* touchpad slide up (finger 0 moves up a third of the pad, no click): the FPS counter on/off, like F2. Once per
       touch; a click during the touch cancels it so the F5 capture never also toggles the counter */
    static int t_down, t_done; static float t_y0;
    if(sdl_gcfinger){ unsigned char st=0; float fx=0, fy=0, fp=0; int got=0;
      for(int i=first;i<last && i<sdl_npad && !got;i++) if(sdl_gcfinger(sdl_pad[i],0,0,&st,&fx,&fy,&fp)==0 && st){ got=1; }
      if(!got){ t_down=0; }
      else if(!t_down){ t_down=1; t_done=0; t_y0=fy; }
      else if(tp){ t_done=1; }
      else if(!t_done && t_y0-fy>0.33f){ t_done=1; extern int g_opt_show_fps; g_opt_show_fps=!g_opt_show_fps;
        LOG("settings: touchpad slide, FPS counter %s\n",g_opt_show_fps? "on" : "off"); } } }
  { /* motion: the first pad with a gyro (DualSense, DualShock 4, Switch Pro...) drives the Switch's six-axis sensor
       (svc_hid.c). SDL: rad/s and m/s^2, x right, y up, z toward you; the Switch: rotations/s and G, mapped as Eden/yuzu do */
    extern volatile float g_motion_gyro[3], g_motion_acc[3]; extern volatile unsigned long long g_motion_ns;
    static SDLGC on_pad; static int said;
    if(sdl_gchassensor && sdl_gcsetsensor && sdl_gcsensor){
      for(int i=first;i<last && i<sdl_npad;i++){ SDLGC g=sdl_pad[i]; if(!sdl_gchassensor(g,2)) continue;
        if(on_pad!=g){ on_pad=g; sdl_gcsetsensor(g,2,1); if(sdl_gchassensor(g,1)) sdl_gcsetsensor(g,1,1);
          if(said<4){ said++; LOG("input: motion controls from the controller's gyro%s\n",sdl_gchassensor(g,1)? " and accelerometer" : ""); } }
        float gy[3]={0,0,0}, ac[3]={0,9.80665f,0};
        if(sdl_gcsensor(g,2,gy,3)==0){ const float tw=6.2831853f;
          if(sdl_gchassensor(g,1)) sdl_gcsensor(g,1,ac,3);
          /* [Input] motion_invert (issue 36: Joy-Cons aimed the wrong way left/right). A mirror, so the motion stays one
             a real controller could make: left/right flips the turns about up and forward and the sideways gravity,
             up/down flips the turns about sideways and forward and the vertical gravity */
          { extern int g_opt_motion_inv; int inv=g_opt_motion_inv;
            if(inv<0){ const char* nm=sdl_gcname(g); inv= nm && (strstr(nm,"Joy-Con") || strstr(nm,"Joy Con") || strstr(nm,"JoyCon"))? 1 : 0; }
            if(inv&1){ gy[1]=-gy[1]; gy[2]=-gy[2]; ac[0]=-ac[0]; }
            if(inv&2){ gy[0]=-gy[0]; gy[2]=-gy[2]; ac[1]=-ac[1]; }
            static int said_inv=-2; if(said_inv!=inv){ said_inv=inv; LOG("input: motion %s\n",inv==0? "as the controller reports it" : inv==1? "left/right flipped" : inv==2? "up/down flipped" : "both axes flipped"); } }
          g_motion_gyro[0]=gy[0]/tw; g_motion_gyro[1]=-gy[2]/tw; g_motion_gyro[2]=gy[1]/tw;
          g_motion_acc[0]=-ac[0]/9.80665f; g_motion_acc[1]=ac[2]/9.80665f; g_motion_acc[2]=-ac[1]/9.80665f;
          g_motion_ns=plat_ns(); }
        break; } } }
  return 1; }

static void set_fullscreen(int on){
  DWORD st=GetWindowLong(g_hwnd,GWL_STYLE);
  if(on && !g_fullscreen){
    MONITORINFO mi={sizeof mi};
    if(GetWindowPlacement(g_hwnd,&g_wp) && GetMonitorInfo(MonitorFromWindow(g_hwnd,MONITOR_DEFAULTTOPRIMARY),&mi)){
      SetWindowLong(g_hwnd,GWL_STYLE,st&~WS_OVERLAPPEDWINDOW);
      SetWindowPos(g_hwnd,HWND_TOP,mi.rcMonitor.left,mi.rcMonitor.top,mi.rcMonitor.right-mi.rcMonitor.left,mi.rcMonitor.bottom-mi.rcMonitor.top,SWP_NOOWNERZORDER|SWP_FRAMECHANGED); }
    ShowCursor(FALSE); g_fullscreen=1;
  } else if(!on && g_fullscreen){
    SetWindowLong(g_hwnd,GWL_STYLE,st|WS_OVERLAPPEDWINDOW); SetWindowPlacement(g_hwnd,&g_wp);
    SetWindowPos(g_hwnd,NULL,0,0,0,0,SWP_NOMOVE|SWP_NOSIZE|SWP_NOZORDER|SWP_NOOWNERZORDER|SWP_FRAMECHANGED);
    ShowCursor(TRUE); g_fullscreen=0; }
}

/* fullscreen on/off from any thread (in-game menu, settings): done on the window thread */
/* the front end (same thread as the window) switches fullscreen with the game's own code, cursor kept visible */
void backend_fe_fullscreen(int on){ if((on!=0)==(g_fullscreen!=0)) return; set_fullscreen(on); if(on) ShowCursor(TRUE); }
void backend_set_fullscreen(int on){ if(g_hwnd) PostMessageA(g_hwnd,WM_APP+11,(WPARAM)(on!=0),0); }
int backend_is_fullscreen(void){ return g_fullscreen; }
void backend_release_keys(void){ memset(keys_down,0,sizeof keys_down); keys_tapped=0; }
void backend_request_quit(void){ if(g_hwnd) PostMessageA(g_hwnd,WM_CLOSE,0,0); }   /* the in-game menu's Quit */
void* backend_hwnd(void){ return g_hwnd; }

/* optional: launch the Lossless Scaling app next to the game (lossless_scaling=1).
   This path doesn't touch its dll, the app just captures our window. */
static int file_exists_(const char* p){ DWORD a=GetFileAttributesA(p); return a!=INVALID_FILE_ATTRIBUTES && !(a&FILE_ATTRIBUTE_DIRECTORY); }

static int ls_find(char* out){
  if(g_ls_path[0] && file_exists_(g_ls_path)){ strcpy(out,g_ls_path); return 1; }
  static char libs[10][600]; int nl=0;
  typedef LONG (WINAPI*RGV)(HKEY,LPCSTR,LPCSTR,DWORD,LPDWORD,PVOID,LPDWORD);
  HMODULE a=LoadLibraryA("advapi32.dll"); RGV rgv= a? (RGV)GetProcAddress(a,"RegGetValueA") : NULL;
  char sp[600]; DWORD sz=sizeof sp;
  if(rgv && rgv(HKEY_CURRENT_USER,"Software\\Valve\\Steam","SteamPath",0x0000ffff,NULL,sp,&sz)==0 && sp[0]){ strncpy(libs[nl],sp,599); libs[nl][599]=0; nl++; }
  strcpy(libs[nl++],"C:\\Program Files (x86)\\Steam"); strcpy(libs[nl++],"C:\\Program Files\\Steam");
  { char vdf[700]; snprintf(vdf,sizeof vdf,"%s\\steamapps\\libraryfolders.vdf",libs[0]); FILE* f=fopen(vdf,"r");
    if(f){ char ln[800]; while(fgets(ln,sizeof ln,f) && nl<10){ char* p=strstr(ln,"\"path\""); if(!p) continue; p=strchr(p+6,'"'); if(!p) continue; p++; char* e=strchr(p,'"'); if(!e) continue; *e=0;
        int k=0; for(char* q=p;*q && k<599;q++){ if(q[0]=='\\' && q[1]=='\\') q++; libs[nl][k++]=*q; } libs[nl][k]=0; nl++; }
      fclose(f); } }
  for(int i=0;i<nl;i++){ char c[800]; snprintf(c,sizeof c,"%s\\steamapps\\common\\Lossless Scaling\\LosslessScaling.exe",libs[i]); for(char* q=c;*q;q++) if(*q=='/') *q='\\';
    if(file_exists_(c)){ strcpy(out,c); return 1; } }
  return 0; }

static void ls_launch(void){
  if(!g_ls_mode) return;
  if(FindWindowA(NULL,"Lossless Scaling")){ LOG("lossless scaling: already running\n"); return; }
  char p[1024]; if(!ls_find(p)){ LOG("lossless scaling: not found (install it from Steam, or set lossless_path=C:\\...\\LosslessScaling.exe in the .ini)\n"); return; }
  char dir[1024]; strcpy(dir,p); char* sl=strrchr(dir,'\\'); if(sl) *sl=0;
  STARTUPINFOA si; memset(&si,0,sizeof si); si.cb=sizeof si; si.dwFlags=STARTF_USESHOWWINDOW; si.wShowWindow=SW_SHOWMINNOACTIVE; PROCESS_INFORMATION pi;
  if(CreateProcessA(p,NULL,NULL,NULL,FALSE,0,NULL,dir,&si,&pi)){ CloseHandle(pi.hThread); CloseHandle(pi.hProcess); LOG("lossless scaling: started (%s)\n",p); }
  else LOG("lossless scaling: could not open %s (error %lu)\n",p,(unsigned long)GetLastError());
  SetForegroundWindow(g_hwnd); }

/* window title update for lsfg on/off, posted from the GPU thread */
static char g_title[256];

void backend_lsfg_state(int on, int mult){ if(g_hwnd) PostMessageA(g_hwnd,WM_APP+7,(WPARAM)on,(LPARAM)mult); }
/* F7 recording state in the title bar */
volatile int g_rec_toggle;

void backend_rec_state(int on){ if(g_hwnd) PostMessageA(g_hwnd,WM_APP+8,(WPARAM)on,0); }
static const char* HELP=
  "Metroid Prime 4 Beyond - controls\n\n"
  "XInput (Xbox) controller: same as the Switch controller (A/B swapped by position).\n\n"
  "Keyboard:\n"
  "  Arrows = D-Pad     W A S D = Left stick    I J K L = Right stick\n"
  "  X / Space = A    Z = B    C = X    V = Y\n"
  "  Q = L   E = R   1 = ZL   3 = ZR   Enter = +   Backspace = -\n\n"
  "F1 = menu   F3 = screenshot   F4 = FPS limit 60 / unlimited   F5 = diagnostic dump (trace)\n"
  "F7 = record .mp4 video (press F7 again to stop; saved in the recordings folder)\n"
  "F8 = instant full-resolution screenshot (PNG in the captures folder)\n"
  "F11 / Alt+Enter = fullscreen   Esc = quit";

/* ---------------------------------------------------------------- keyboard and mouse bindings (keybind.h)
   Each Switch input takes up to two keys or mouse buttons, bind_<input> in the [Input] section, changed on the Play
   screen and in the F1 menu (Controls). The defaults are the PC shooter layout for Prime 4's dual stick scheme. Held keys
   are kept as virtual keys and looked up at each poll (g_bind_key, rebuilt when a binding changes), so a key rebound
   while held still lets go of what it pressed. Bits: 0-15 the Switch buttons, 40-47 stick directions (turned into
   axes in video_poll), 48 the lasso key (video_poll) */
typedef struct { const char* key; const char* label; int bit; int def[BIND_SLOTS]; } BindInput;
static const BindInput BIND_IN[]={
  {"bind_a","A",0,{'E',VK_RETURN}}, {"bind_b","B",1,{VK_SPACE,VK_BACK}}, {"bind_x","X",2,{'Q',0}}, {"bind_y","Y",3,{VK_CONTROL,'C'}},
  {"bind_l","L",6,{VK_SHIFT,0}}, {"bind_r","R",7,{'F',BIND_MOUSE+2}}, {"bind_zl","ZL",8,{BIND_MOUSE+1,0}}, {"bind_zr","ZR",9,{BIND_MOUSE+0,0}},
  {"bind_plus","Plus",10,{'V',0}}, {"bind_minus","Minus",11,{VK_TAB,0}},   /* and Esc, always (bind_rebuild) */
  {"bind_lstick","L-stick click",4,{'R',0}}, {"bind_rstick","R-stick click",5,{'T',0}},
  {"bind_dpad_up","D-pad up",13,{VK_UP,'1'}}, {"bind_dpad_down","D-pad down",15,{VK_DOWN,'4'}},
  {"bind_dpad_left","D-pad left",12,{VK_LEFT,'2'}}, {"bind_dpad_right","D-pad right",14,{VK_RIGHT,'3'}},
  {"bind_lstick_up","Left stick up",41,{'W',0}}, {"bind_lstick_down","Left stick down",43,{'S',0}},
  {"bind_lstick_left","Left stick left",40,{'A',0}}, {"bind_lstick_right","Left stick right",42,{'D',0}},
  {"bind_rstick_up","Right stick up",45,{'I',0}}, {"bind_rstick_down","Right stick down",47,{'K',0}},
  {"bind_rstick_left","Right stick left",44,{'J',0}}, {"bind_rstick_right","Right stick right",46,{'L',0}},
  {"bind_lasso","Lasso (L-stick click, hold: pull up)",48,{'G',0}}};
#define BIND_N ((int)(sizeof BIND_IN/sizeof *BIND_IN))
/* names: the ini's (no spaces, no commas) and the one shown; keys not listed are Key<code> */
static const struct { int vk; const char* ini; const char* show; } BIND_KEYS[]={
  {VK_BACK,"Backspace","Backspace"},{VK_TAB,"Tab","Tab"},{VK_RETURN,"Enter","Enter"},{VK_SHIFT,"Shift","Shift"},{VK_CONTROL,"Ctrl","Ctrl"},
  {VK_MENU,"Alt","Alt"},{VK_PAUSE,"Pause","Pause"},{VK_CAPITAL,"CapsLock","Caps Lock"},{VK_ESCAPE,"Escape","Esc"},{VK_SPACE,"Space","Space"},
  {VK_PRIOR,"PageUp","Page Up"},{VK_NEXT,"PageDown","Page Down"},{VK_END,"End","End"},{VK_HOME,"Home","Home"},{VK_LEFT,"Left","Left"},
  {VK_UP,"Up","Up"},{VK_RIGHT,"Right","Right"},{VK_DOWN,"Down","Down"},{VK_INSERT,"Insert","Insert"},{VK_DELETE,"Delete","Delete"},
  {VK_LWIN,"LWin","Win"},{VK_RWIN,"RWin","Win"},{VK_APPS,"Apps","Menu key"},{VK_MULTIPLY,"Num*","Num *"},{VK_ADD,"Num+","Num +"},
  {VK_SUBTRACT,"Num-","Num -"},{VK_DECIMAL,"Num.","Num ."},{VK_DIVIDE,"Num/","Num /"},{VK_NUMLOCK,"NumLock","Num Lock"},
  {VK_SCROLL,"ScrollLock","Scroll Lock"},{VK_OEM_1,"Semicolon",";"},{VK_OEM_PLUS,"Equals","="},{VK_OEM_COMMA,"Comma",","},
  {VK_OEM_MINUS,"Minus","-"},{VK_OEM_PERIOD,"Period","."},{VK_OEM_2,"Slash","/"},{VK_OEM_3,"Backquote","`"},{VK_OEM_4,"LBracket","["},
  {VK_OEM_5,"Backslash","\\"},{VK_OEM_6,"RBracket","]"},{VK_OEM_7,"Quote","'"},{VK_OEM_102,"OEM102","<"}};
static int g_bind[BIND_N][BIND_SLOTS];
static volatile u64 g_bind_key[256], g_bind_mouse[5];   /* virtual key / mouse button -> the input bits it presses */
static char g_bind_ini[BIND_MOUSE+5][16], g_bind_show[BIND_MOUSE+5][16], g_bind_def[BIND_N][40];
static volatile int g_bind_ready;

const char* bind_refused(int code, int fast_forward){
  if(code>=BIND_MOUSE && code<BIND_MOUSE+5) return NULL;
  if(code<=0 || code>=255) return "That key can't be bound";
  if(code>=VK_F1 && code<=VK_F12) return "F1 to F12 are hotkeys";
  if(code==VK_ESCAPE) return "Esc is the menu key";
  if(code==VK_MENU) return "Alt is for Alt+Enter and Alt+F4";
  if(code==VK_LWIN || code==VK_RWIN) return "The Windows key can't be bound";
  if(code==VK_TAB && fast_forward) return "Tab is fast forward while that is on";
  return NULL; }
static int bind_code_of(const char* t){
  static const struct { const char* n; int vk; } AKA[]={{"Esc",VK_ESCAPE},{"Control",VK_CONTROL},{"Return",VK_RETURN}};
  for(int c=1;c<BIND_MOUSE+5;c++) if(g_bind_ini[c][0] && !_stricmp(t,g_bind_ini[c])) return c;
  for(size_t i=0;i<sizeof AKA/sizeof *AKA;i++) if(!_stricmp(t,AKA[i].n)) return AKA[i].vk;
  return 0; }
/* key: the ini key, to log what is left out (the menus parse every frame: quiet) */
static int bind_parse_(const char* v, int c[BIND_SLOTS], const char* key){
  int n=0; for(int s=0;s<BIND_SLOTS;s++) c[s]=0;
  while(v && *v){ char t[32]; int k=0;
    while(*v && *v!=','){ if(*v!=' ' && *v!='\t' && k<31) t[k++]=*v; v++; }   /* "Page Up" is PageUp */
    t[k]=0; if(*v==',') v++;
    if(!t[0] || !strcmp(t,"-") || !_stricmp(t,"none")) continue;
    int code=bind_code_of(t); const char* why= code? bind_refused(code,0) : "not a key name";
    if(why){ if(key) LOG("input: %s: %s left out (%s)\n",key,t,why); continue; }
    if(n && c[0]==code) continue;
    if(n==BIND_SLOTS){ if(key) LOG("input: %s: %s left out (two keys at most)\n",key,t); continue; }
    c[n++]=code; }
  return n; }
static void bind_fmt_(const int c[BIND_SLOTS], char* out, int cap){
  int n=0; if(cap>0) out[0]=0;
  for(int s=0;s<BIND_SLOTS;s++) if(c[s]>0 && c[s]<BIND_MOUSE+5 && n<cap) n+=snprintf(out+n,(size_t)(cap-n),"%s%s",n? "," : "",g_bind_ini[c[s]]); }
static void bind_rebuild(void){
  u64 key[256]={0}, mouse[5]={0};
  for(int i=0;i<BIND_N;i++) for(int s=0;s<BIND_SLOTS;s++){ int c=g_bind[i][s]; u64 m=1ull<<BIND_IN[i].bit;
    if(c>0 && c<256) key[c]|=m; else if(c>=BIND_MOUSE && c<BIND_MOUSE+5) mouse[c-BIND_MOUSE]|=m; }
  key[VK_ESCAPE]|=1ull<<11;   /* Esc is always Minus (the game's menu): a hotkey, not bindable */
  for(int i=0;i<256;i++) g_bind_key[i]=key[i];
  for(int i=0;i<5;i++) g_bind_mouse[i]=mouse[i]; }
static void bind_init(void){
  if(g_bind_ready) return;
  for(int c=1;c<BIND_MOUSE+5;c++){ char* n=g_bind_ini[c]; char* s=g_bind_show[c];
    if(c>=BIND_MOUSE){ snprintf(n,16,"Mouse%d",c-BIND_MOUSE+1); snprintf(s,16,"Mouse %d",c-BIND_MOUSE+1); }
    else if((c>='A' && c<='Z') || (c>='0' && c<='9')){ snprintf(n,16,"%c",c); snprintf(s,16,"%c",c); }
    else if(c>=VK_NUMPAD0 && c<=VK_NUMPAD9){ snprintf(n,16,"Num%d",c-VK_NUMPAD0); snprintf(s,16,"Num %d",c-VK_NUMPAD0); }
    else if(c>=VK_F1 && c<=VK_F24){ snprintf(n,16,"F%d",c-VK_F1+1); snprintf(s,16,"F%d",c-VK_F1+1); }
    else if(c<256){ snprintf(n,16,"Key%d",c); snprintf(s,16,"Key %d",c); } }
  for(size_t j=0;j<sizeof BIND_KEYS/sizeof *BIND_KEYS;j++){ int c=BIND_KEYS[j].vk;
    snprintf(g_bind_ini[c],16,"%s",BIND_KEYS[j].ini); snprintf(g_bind_show[c],16,"%s",BIND_KEYS[j].show);
    if(c>=VK_OEM_1){ UINT ch=MapVirtualKeyA((UINT)c,MAPVK_VK_TO_CHAR)&0x7FFF; if(ch>0x20 && ch<0x7F) snprintf(g_bind_show[c],16,"%c",(char)ch); } }   /* what this keyboard layout prints on it */
  for(int i=0;i<BIND_N;i++){ for(int s=0;s<BIND_SLOTS;s++) g_bind[i][s]=BIND_IN[i].def[s]; bind_fmt_(BIND_IN[i].def,g_bind_def[i],sizeof g_bind_def[i]); }
  bind_rebuild(); g_bind_ready=1; }

int bind_count(void){ return BIND_N; }
const char* bind_input_key(int i){ return i>=0 && i<BIND_N? BIND_IN[i].key : NULL; }
const char* bind_input_label(int i){ return i>=0 && i<BIND_N? BIND_IN[i].label : NULL; }
int bind_input_bit(int i){ return i>=0 && i<BIND_N? BIND_IN[i].bit : -1; }
const char* bind_default(int i){ bind_init(); return i>=0 && i<BIND_N? g_bind_def[i] : ""; }
int bind_parse(const char* v, int c[BIND_SLOTS]){ bind_init(); return bind_parse_(v,c,NULL); }
void bind_format(const int c[BIND_SLOTS], char* out, int cap){ bind_init(); bind_fmt_(c,out,cap); }
const char* bind_code_name(int code){ bind_init(); return code>0 && code<BIND_MOUSE+5 && g_bind_show[code][0]? g_bind_show[code] : NULL; }
const char* bind_key_name(int bit, int slot){ bind_init();
  if(slot<0 || slot>=BIND_SLOTS) return NULL;
  for(int i=0;i<BIND_N;i++) if(BIND_IN[i].bit==bit) return bind_code_name(g_bind[i][slot]);
  return NULL; }
int bind_code_from_msg(unsigned m, unsigned long long w, long long l){
  if(m==WM_KEYDOWN || m==WM_SYSKEYDOWN) return (l & (1LL<<30)) || w==0 || w>255? -1 : (int)w;
  switch(m){ case WM_LBUTTONDOWN: return BIND_MOUSE; case WM_RBUTTONDOWN: return BIND_MOUSE+1; case WM_MBUTTONDOWN: return BIND_MOUSE+2;
    case WM_XBUTTONDOWN: return HIWORD(w)==XBUTTON1? BIND_MOUSE+3 : BIND_MOUSE+4; }
  return 0; }
/* [Input] bind_<input>: a missing line keeps the default */
static void bind_ini(const char* k, const char* v){ bind_init();
  for(int i=0;i<BIND_N;i++) if(!strcmp(k,BIND_IN[i].key)){ bind_parse_(v,g_bind[i],k); bind_rebuild(); } }
/* mouse_buttons, the older option: Switch button names for the left, right, middle, back and forward mouse buttons.
   Anything but its default replaces the mouse buttons of every input; one with two keys already loses its second */
int bind_mouse_buttons(int i, const char* mb, const char* value, char* out, int cap){
  static const struct { const char* n; int bit; } N[]={{"a",0},{"b",1},{"x",2},{"y",3},{"lstick",4},{"rstick",5},{"l",6},{"r",7},
    {"zl",8},{"zr",9},{"plus",10},{"minus",11}};
  bind_init();
  if(i<0 || i>=BIND_N || !mb || !*mb || !strcmp(mb,"zr,zl,r,-,-") || !strcmp(mb,"y,l,r,-,-")) return 0;   /* the default, and Metroid Dread's old one */
  int c[BIND_SLOTS], k[BIND_SLOTS]={0}, n=0; bind_parse_(value,c,NULL);
  for(int s=0;s<BIND_SLOTS;s++) if(c[s] && c[s]<BIND_MOUSE) k[n++]=c[s];
  const char* p=mb;
  for(int j=0;j<5;j++){ char t[16]; int q=0; while(*p==' ') p++; while(*p && *p!=',' && q<15) t[q++]=(char)tolower((unsigned char)*p++); t[q]=0; if(*p==',') p++;
    for(size_t m=0;m<sizeof N/sizeof *N;m++) if(!strcmp(t,N[m].n) && N[m].bit==BIND_IN[i].bit){ if(n<BIND_SLOTS) k[n++]=BIND_MOUSE+j; else k[BIND_SLOTS-1]=BIND_MOUSE+j; } }
  bind_fmt_(k,out,cap); return 1; }
void bind_mouse_buttons_apply(const char* mb){
  extern void ini_set(const char*, const char*); int moved=0; bind_init();
  for(int i=0;i<BIND_N;i++){ char cur[40], nv[40]; bind_fmt_(g_bind[i],cur,sizeof cur);
    if(bind_mouse_buttons(i,mb,cur,nv,sizeof nv) && strcmp(cur,nv)){ bind_parse_(nv,g_bind[i],NULL); ini_set(BIND_IN[i].key,nv); moved=1; } }
  if(moved){ bind_rebuild(); LOG("input: mouse_buttons=%s moved into the bind_ lines of the .ini\n",mb); } }
static u64 keymap(WPARAM k){ return k<256? g_bind_key[k] : 0; }
/* the bindings of the keys held now (keys_down: a bit per virtual key) */
static u64 keys_bits(void){ u64 k=0;
  for(int w=0;w<4;w++){ u64 m=keys_down[w]; while(m){ k|=g_bind_key[w*64+__builtin_ctzll(m)]; m&=m-1; } }
  return k; }

extern int fe_wndproc(void* h, unsigned m, unsigned long long w, long long l, long long* result);   /* beyond_ui/fe.cpp */
extern int ov_wndproc(void* h, unsigned m, unsigned long long w, long long l);   /* beyond_ui/ov.cpp: 1 = the menu took it */
extern int ov_is_open(void);
static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l){
  if(h==g_fe_hwnd) return DefWindowProcA(h,m,w,l);
  if(m==WM_SIZE){ g_ww=LOWORD(l); g_wh=HIWORD(l); if(g_ww<1) g_ww=1; if(g_wh<1) g_wh=1; }
  if(g_fe_mode){ long long r=0; if(fe_wndproc(h,m,w,l,&r)) return (LRESULT)r; return DefWindowProcA(h,m,w,l); }
  if(m==WM_APP+11){ set_fullscreen((int)w); return 0; }
  if(!(m==WM_KEYDOWN && w==VK_F11) && !(m==WM_SYSKEYDOWN && w==VK_RETURN) && ov_wndproc(h,m,w,l)) return 0;
  switch(m){
  case WM_CLOSE: LOG("window: closed by the user or the system\n"); g_quit=1; return 0;
  case WM_QUERYENDSESSION: LOG("window: Windows is logging off / shutting down\n"); break;
  case WM_POWERBROADCAST: if(w==PBT_APMSUSPEND) LOG("window: the PC is going to sleep\n"); else if(w==PBT_APMRESUMEAUTOMATIC) LOG("window: the PC resumed from sleep\n"); break;
  case WM_ERASEBKGND: return 1;   /* GL/Vulkan cover the whole client area: a GDI erase with the black class brush blinks the screen (fullscreen Vulkan) */
  case WM_SIZE: g_ww=LOWORD(l); g_wh=HIWORD(l); if(g_ww<1) g_ww=1; if(g_wh<1) g_wh=1; return 0;
  case WM_SYSKEYDOWN: if(w==VK_RETURN){ if(!(l&(1<<30))) set_fullscreen(!g_fullscreen); return 0; } if(w==VK_F4) break; /* let Alt+F4 through */
  /* fallthrough */
  case WM_KEYDOWN:
    /* a held key auto-repeats (bit 30): the one-shot actions below only fire on the first press,
       or holding F7 would start and stop the recording every frame */
    if((l&(1<<30)) && (w==VK_F1||w==VK_F3||w==VK_F4||w==VK_F5||w==VK_F7||w==VK_F8||w==VK_F11)) return 0;
    if(w==VK_F11){ set_fullscreen(!g_fullscreen); return 0; }
    if(w==VK_F1){ return 0; }   /* the in-game menu (ov_wndproc) */
    if(0){ MessageBoxA(h,HELP,"Metroid Prime 4 Beyond",MB_OK); }
    if(w==VK_F3){ g_shot_req=1; return 0; }
    if(w==VK_F2){ if(l & (1L<<30)) return 0; extern int g_opt_show_fps; g_opt_show_fps=!g_opt_show_fps; LOG("settings: F2 FPS counter %s\n",g_opt_show_fps? "on" : "off"); return 0; }
    { extern int dk_devmode(void); if((w==VK_F7 || w==VK_F9) && !dk_devmode()) return 0; }   /* diagnostics: developer builds only (devkit_stub.c leaves them off) */
    if(w==VK_F7){ g_rec_toggle=1; return 0; }
    if(w==VK_F9){ if(l & (1L<<30)) return 0;   /* FOV test: which tan site to leave at the game's angle (cheats.c) */
      extern volatile int g_fov_bisect, g_fov_tan_n; extern volatile unsigned long long g_fov_tan_site[64];
      int n=g_fov_tan_n; g_fov_bisect= g_fov_bisect+1>n+1? 0 : g_fov_bisect+1; char t[96];
      if(!g_fov_bisect) snprintf(t,sizeof t,"FOV test: off (every site widened)");
      else if(g_fov_bisect==1) snprintf(t,sizeof t,"FOV test: every tan site at the game's angle");
      else snprintf(t,sizeof t,"FOV test %d of %d: tan site main+%llx at the game's angle",g_fov_bisect-1,n,(unsigned long long)g_fov_tan_site[g_fov_bisect-2]);
      SetWindowTextA(h,t); LOG("%s\n",t); return 0; }
    { extern int g_opt_ff; if(w==VK_TAB && g_opt_ff){ if(!(l & (1L<<30))){ extern volatile int g_ff_presses; g_ff_presses++; } return 0; } }   /* fast forward toggle (fast_forward=1); else Tab is the menu */
    if(w==VK_F8){ extern volatile int g_shot8_req, g_vkcap_req; g_shot8_req=1; g_vkcap_req=1; return 0; }   /* the second: Native Vulkan's capture */
    if(w==VK_F5){ extern volatile int g_vkcap_req; capture_hotkey(); g_vkcap_req=2; return 0; }
    if(w==VK_F4){ if(l & (1L<<30)) return 0; g_opt_fps= g_opt_fps==0? 1 : 0; char t[64]; snprintf(t,sizeof t,"FPS limit: %s",g_opt_fps==0? "unlimited" : "60"); SetWindowTextA(h,t); LOG("settings: F4 fps_limit=%d\n",g_opt_fps); { extern void ini_set(const char*, const char*); char v[8]; snprintf(v,sizeof v,"%d",g_opt_fps); ini_set("fps_limit",v); } return 0; }
    if(w<256){ keys_down[w>>6]|=1ull<<(w&63); if(test_tap_sample) keys_tapped|=keymap(w); } return 0;
  case WM_SYSKEYUP: case WM_KEYUP: if(w<256) keys_down[w>>6]&=~(1ull<<(w&63)); return 0;
  case WM_KILLFOCUS: memset(keys_down,0,sizeof keys_down);keys_tapped=0; InterlockedExchange(&g_mbtn,0); ClipCursor(NULL); ReleaseCapture(); return 0;
  case WM_APP+8: { char t[300]; if(w) snprintf(t,sizeof t,"%s  |  RECORDING (F7 to stop)",g_title); else snprintf(t,sizeof t,"%s  |  Video saved in the recordings folder",g_title); SetWindowTextA(h,t); return 0; }
  case WM_APP+10: { char t[400]; char* s=(char*)l; if(s){ snprintf(t,sizeof t,"%s  |  %s",g_title,s); free(s); } else snprintf(t,sizeof t,"%s",g_title); SetWindowTextA(h,t); return 0; }   /* backend_status_win */
  case WM_APP+9: { char t[160]; if(w) snprintf(t,sizeof t,"%s  |  FAST FORWARD x%d (Tab or L3+R3)",g_title,(int)l); else snprintf(t,sizeof t,"%s",g_title); SetWindowTextA(h,t); return 0; }
  case WM_APP+7: { char t[160]; if(w) snprintf(t,sizeof t,"%s  |  LSFG ON x%d (frame generation)",g_title,(int)l); else snprintf(t,sizeof t,"%s  |  LSFG standby",g_title); SetWindowTextA(h,t); return 0; }
  case WM_INPUT: { RAWINPUT ri; UINT sz=sizeof ri;
      if(GetRawInputData((HRAWINPUT)l,RID_INPUT,&ri,&sz,sizeof(RAWINPUTHEADER))!=(UINT)-1 && ri.header.dwType==RIM_TYPEMOUSE &&
         !(ri.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)){ InterlockedExchangeAdd(&g_mdx,ri.data.mouse.lLastX); InterlockedExchangeAdd(&g_mdy,ri.data.mouse.lLastY); }
      break; }   /* DefWindowProc cleans up after the read */
  case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN: case WM_XBUTTONDOWN:
  case WM_LBUTTONUP: case WM_RBUTTONUP: case WM_MBUTTONUP: case WM_XBUTTONUP: {
      LONG bit= (m==WM_LBUTTONDOWN||m==WM_LBUTTONUP)? 1 : (m==WM_RBUTTONDOWN||m==WM_RBUTTONUP)? 2 : (m==WM_MBUTTONDOWN||m==WM_MBUTTONUP)? 4
              : (HIWORD(w)==XBUTTON1? 8 : 16);
      int down= m==WM_LBUTTONDOWN||m==WM_RBUTTONDOWN||m==WM_MBUTTONDOWN||m==WM_XBUTTONDOWN;
      LONG now= down? (g_mbtn|bit) : (g_mbtn&~bit); InterlockedExchange(&g_mbtn,now);
      extern int mouse_aim_button(void);
      if(now && GetCapture()!=h) SetCapture(h); else if(!now) ReleaseCapture();   /* releases still arrive outside the window */
      if(down && (bit&mouse_aim_button())){ RECT c; GetClientRect(h,&c); MapWindowPoints(h,NULL,(POINT*)&c,2); ClipCursor(&c); }   /* aiming: the cursor stays in */
      else if(!down && (bit&mouse_aim_button())) ClipCursor(NULL);
      return (m==WM_XBUTTONDOWN||m==WM_XBUTTONUP)? TRUE : 0; }
  case WM_SETCURSOR: if(LOWORD(l)==HTCLIENT && ov_is_open()){ SetCursor(NULL); return TRUE; }   /* the F1 menu draws its own (ov.cpp), which shows in fullscreen too */
    { extern int g_opt_mouse_aim; if(g_opt_mouse_aim && LOWORD(l)==HTCLIENT){ SetCursor(NULL); return TRUE; } }   /* free aim: no cursor over the game */
    if(g_fullscreen && LOWORD(l)==HTCLIENT){ SetCursor(NULL); return TRUE; } break;
  }
  return DefWindowProcA(h,m,w,l);
}

static char g_title[256];

static void set_pixel_format(HDC dc){
  PIXELFORMATDESCRIPTOR pfd={sizeof pfd,1,PFD_DRAW_TO_WINDOW|PFD_SUPPORT_OPENGL|PFD_DOUBLEBUFFER,PFD_TYPE_RGBA,32};
  pfd.cDepthBits=24; pfd.cStencilBits=8; pfd.iLayerType=PFD_MAIN_PLANE;
  SetPixelFormat(dc,ChoosePixelFormat(dc,&pfd),&pfd); }

/* window + message pump on their own thread so nothing stalls them */
extern int fe_run(void* hwnd);   /* beyond_ui/fe.cpp: its own message loop; 0 = play, 1 = quit */
static void win_thread(void* arg){
  HINSTANCE hi=GetModuleHandle(NULL);
  { /* per-monitor DPI aware, before the first window: without it Windows drew the game at 100% and stretched the
       whole window to the display's scaling (a 2560x1440 screen at 125% saw a 2048x1152 desktop), blurring the
       picture, the HUD and the Play screen. Now a window pixel is a screen pixel */
    static int done; if(!done){ done=1; HMODULE u=GetModuleHandleA("user32.dll");
      typedef BOOL (WINAPI* SPDAC)(HANDLE); SPDAC f= u? (SPDAC)GetProcAddress(u,"SetProcessDpiAwarenessContext") : NULL;
      if(!(f && f((HANDLE)(INT_PTR)-4 /* DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 */))){ typedef BOOL (WINAPI* SPDA)(void); SPDA g= u? (SPDA)GetProcAddress(u,"SetProcessDPIAware") : NULL; if(g) g(); } } }
  extern HCURSOR cursor_game(void);   /* cursor_win32.c: the game's own pointer, on the Play screen and in the F1 menu */
  WNDCLASSA wc={0}; wc.style=CS_OWNDC; wc.lpfnWndProc=wndproc; wc.hInstance=hi; wc.hCursor=cursor_game();
  wc.hIcon=LoadIcon(hi,MAKEINTRESOURCE(1)); if(!wc.hIcon) wc.hIcon=LoadIcon(NULL,IDI_APPLICATION);
  wc.hbrBackground=(HBRUSH)GetStockObject(BLACK_BRUSH); wc.lpszClassName="MetroidPrime4RecompWnd";
  RegisterClassA(&wc);
  RECT r={0,0,1280,720}; AdjustWindowRect(&r,WS_OVERLAPPEDWINDOW,FALSE);
  g_hwnd=CreateWindowA("MetroidPrime4RecompWnd",g_title,WS_OVERLAPPEDWINDOW|(arg? 0 : WS_VISIBLE),CW_USEDEFAULT,CW_USEDEFAULT,r.right-r.left,r.bottom-r.top,NULL,NULL,hi,NULL);
  if(arg){   /* front end first, in this window; the game continues in it after Play */
    /* the Play screen, the game and the EXE all use icon 1, the game's logo: it comes from the window class */
    g_fe_mode=1; g_fe_result=fe_run(g_hwnd); g_fe_mode=0;
    if(g_fe_result){ SetEvent(g_fe_done); return; }   /* the process ends */
    if(g_fullscreen) ShowCursor(FALSE);   /* the front end kept the cursor visible in fullscreen */
    { extern void splash_start(int,int,int,int); RECT cr; POINT tl={0,0}; if(GetClientRect(g_hwnd,&cr) && ClientToScreen(g_hwnd,&tl)) splash_start(tl.x,tl.y,tl.x+cr.right,tl.y+cr.bottom); }   /* splash_win32.c, until the first swap */
    SetEvent(g_fe_done); WaitForSingleObject(g_video_go,INFINITE);
    { /* The front end drew with a D3D11 flip-model swapchain. Once DXGI has had such a swapchain on a window, OpenGL
         and Vulkan presents to that window never reach the screen (MEASURED 2026-10-22: after Play the Play screen
         stayed up while the game ran, OpenGL and Vulkan, windowed and fullscreen). The game gets a new window in the
         same place, size and fullscreen state; the front end's goes. g_wp keeps the windowed placement for F11 */
      HWND old=g_hwnd; int fs=g_fullscreen; WINDOWPLACEMENT wp={sizeof wp};
      if(fs) wp=g_wp; else GetWindowPlacement(old,&wp);   /* fullscreen: the windowed placement it was entered from */
      HWND nw=CreateWindowA("MetroidPrime4RecompWnd",g_title,WS_OVERLAPPEDWINDOW,CW_USEDEFAULT,CW_USEDEFAULT,1280,720,NULL,NULL,hi,NULL);
      if(nw){ g_fe_hwnd=old; g_hwnd=nw;
        if(fs){ wp.showCmd=SW_HIDE; SetWindowPlacement(nw,&wp); g_fullscreen=0; ShowCursor(TRUE); set_fullscreen(1); }   /* as F11 does: borderless over the monitor, g_wp saved */
        else SetWindowPlacement(nw,&wp);   /* normal or maximized, as the player left it */
        ShowWindow(nw,SW_SHOW); SetForegroundWindow(nw);
        ShowWindow(old,SW_HIDE); DestroyWindow(old);
        { RECT cr; GetClientRect(nw,&cr); g_ww=cr.right>0? cr.right : 1; g_wh=cr.bottom>0? cr.bottom : 1; }
        LOG("window: the game continues in a new window (%dx%d%s)\n",g_ww,g_wh,g_fullscreen? ", fullscreen" : ""); }
      else WARN("window: could not make the game's window: the picture may not show\n"); }
    SetWindowTextA(g_hwnd,g_title);
    if(!g_want_fs && g_fullscreen) set_fullscreen(0); }
  /* a window with a GL pixel format can't take a Vulkan swapchain reliably: with renderer=vulkan the GL
     context lives on a hidden window and the visible one is left to Vulkan */
  if(g_want_vk){ WNDCLASSA gc={0}; gc.style=CS_OWNDC; gc.lpfnWndProc=DefWindowProcA; gc.hInstance=hi; gc.lpszClassName="MetroidPrime4RecompGL";   /* own class: its size must not reach wndproc */
    RegisterClassA(&gc); g_glwnd=CreateWindowA("MetroidPrime4RecompGL","Metroid Prime 4 Beyond GL",WS_POPUP,0,0,64,64,NULL,NULL,hi,NULL); }
  g_hdc=GetDC(g_glwnd? g_glwnd : g_hwnd);
  { extern int g_snxvk_want; if(!g_snxvk_want) set_pixel_format(g_hdc); }   /* native Vulkan: no GL pixel format on its window (set later if it falls back) */
  { /* each shader compile thread binds its context to a hidden window of its own: bound to the game's window, NVIDIA's
       driver deadlocked them with SwapBuffers on it (compile threads stuck in glGetProgramiv(GL_LINK_STATUS) after a
       job or two, the GL thread stuck in SwapBuffers when draws didn't wait for shaders). Made here so this thread's
       message loop serves them */
    WNDCLASSA wc2={0}; wc2.style=CS_OWNDC; wc2.lpfnWndProc=DefWindowProcA; wc2.hInstance=hi; wc2.lpszClassName="MetroidPrime4RecompGLW"; RegisterClassA(&wc2);
    for(int i=0;i<8;i++){ HWND w=CreateWindowA("MetroidPrime4RecompGLW","",WS_POPUP,0,0,1,1,NULL,NULL,hi,NULL); if(!w) break;
      g_wdc[i]=GetDC(w); set_pixel_format(g_wdc[i]); } }
  if(g_want_fs) set_fullscreen(1);
  ShowWindow(g_hwnd,SW_SHOW);
  { RAWINPUTDEVICE d={1,2,0,g_hwnd}; if(!RegisterRawInputDevices(&d,1,sizeof d)) LOG("input: raw mouse input unavailable: no mouse free aim\n"); }   /* generic desktop mouse */
  ls_launch();
  SetEvent(g_ready);
  MSG msg; while(GetMessageA(&msg,NULL,0,0)>0){ TranslateMessage(&msg); DispatchMessageA(&msg); }
  g_quit=1;
}

void video_init(const char* title){
  { extern void (*g_backend_status)(const char*); g_backend_status=backend_status_win; }
  test_tap_sample=getenv("SWR_AUTOMATION_INPUT")!=NULL;
  snprintf(g_title,sizeof g_title,"%s",title);
  bind_init();   /* the default bindings when the ini has no bind_ lines */
  xinput_load(); sdl_load(); timeBeginPeriod(1);
  if(!g_win_started){ g_ready=CreateEventA(NULL,TRUE,FALSE,NULL); _beginthread(win_thread,1<<20,NULL); }
  else SetEvent(g_video_go);   /* the front end ran in the window: continue there */
  WaitForSingleObject(g_ready,INFINITE);
  g_start=plat_ns(); if(getenv("SWR_REC")) g_rec_toggle=1;
  if(!getenv("SWR_TEST_SCRIPT") && !getenv("SWR_TEST_EXIT_FRAME") && !getenv("SWR_TEST_RECORD")) discord_start();
  { /* under Proton the driver is Mesa; glthread has to be enabled from the Steam launch options */
    HMODULE nt=GetModuleHandleA("ntdll.dll"); if(nt && GetProcAddress(nt,"wine_get_version"))
      LOG("Proton/Wine detected: for more FPS put   mesa_glthread=true %%command%%   in the game's Steam launch options (moves the OpenGL driver work to another core)\n"); }
  { extern int snxvk_start(void); extern int g_snxvk_want;
    if(g_snxvk_want && snxvk_start()) return;   /* renderer=vulkan_native: the ScarletNX Vulkan renderer draws, no GL */
    if(g_snxvk_want) set_pixel_format(g_hdc); }
  extern void gpu_gl_start(void); gpu_gl_start();
}

/* Play screen / first-run setup before the game starts (main.c). 0 = go on with the game, 1 = quit.
   Skipped for test runs (replays, exit frame, --no-launcher) and when the front end decides to (skip_launcher=1, --play). */
extern int fe_should_show(int argc, char** argv, const char* exedir, const char* exename);   /* beyond_ui/fe.cpp */
int backend_frontend(int argc, char** argv, const char* exedir, const char* exename){
  if(!getenv("SWR_FE_TEST") && (getenv("SWR_TEST_SCRIPT") || getenv("SWR_TEST_EXIT_FRAME") || getenv("SWR_TEST_RECORD"))) return 0;   /* SWR_FE_TEST: front-end tests */
  for(int i=1;i<argc;i++) if(!strcmp(argv[i],"--no-launcher")) return 0;
  if(!fe_should_show(argc,argv,exedir,exename)) return 0;
  snprintf(g_title,sizeof g_title,"Metroid Prime 4 Beyond");
  g_ready=CreateEventA(NULL,TRUE,FALSE,NULL); g_fe_done=CreateEventA(NULL,TRUE,FALSE,NULL); g_video_go=CreateEventA(NULL,TRUE,FALSE,NULL);
  g_win_started=1; _beginthread(win_thread,1<<20,(void*)1);
  WaitForSingleObject(g_fe_done,INFINITE);
  return g_fe_result; }

#ifdef SWR_HAVE_SNXVK
/* the window side of renderer=vulkan_native (snxvk_glue.c): the loader, the instance extensions and a surface on g_hwnd */
void* backend_vk_loader(void){ HMODULE m=LoadLibraryA("vulkan-1.dll"); return m? (void*)GetProcAddress(m,"vkGetInstanceProcAddr") : NULL; }
const char* const* backend_vk_extensions(u32* n){ static const char* const e[2]={"VK_KHR_surface","VK_KHR_win32_surface"}; *n=2; return e; }
int backend_vk_surface(void* instance, u64* surface){
  typedef void* (__stdcall *GIPA)(void*,const char*); typedef int (__stdcall *CWS)(void*,const void*,const void*,u64*);
  struct { int sType; const void* pNext; u32 flags; HINSTANCE hinstance; HWND hwnd; } ci={1000009000,NULL,0,GetModuleHandle(NULL),g_hwnd};
  GIPA gipa=(GIPA)backend_vk_loader(); CWS cws= gipa? (CWS)gipa(instance,"vkCreateWin32SurfaceKHR") : NULL;
  if(!cws || cws(instance,&ci,NULL,surface)){ LOG("vulkan_native: no Vulkan surface on the window\n"); return 0; }
  return 1; }
u32 backend_window_generation(void){ return 1; }   /* the swapchain follows the window size by itself */
void backend_window_safe(int* x, int* y, int* w, int* h){ *x=0; *y=0; *w=g_ww; *h=g_wh; }
int backend_window_shown(void){ return g_hwnd && !IsIconic(g_hwnd); }
void* backend_window_monitor(void){ return g_hwnd? (void*)MonitorFromWindow(g_hwnd,MONITOR_DEFAULTTOPRIMARY) : NULL; }   /* HDR peak lookup (snxvk_glue.c) */
#endif

/* ---------------------------------------------------------------- GL, GPU thread */
typedef HGLRC (WINAPI *CCA)(HDC,HGLRC,const int*);
typedef BOOL (WINAPI *SWI)(int);
static void* backend_gl_proc_raw(const char* n);
#include "vk_present.inc"

int backend_gl_create(void){
  HGLRC tmp=wglCreateContext(g_hdc); if(!tmp) return 0;
  wglMakeCurrent(g_hdc,tmp);
  CCA cca=(CCA)wglGetProcAddress("wglCreateContextAttribsARB");
  static const int vers[4][2]={{4,6},{4,5},{4,4},{4,3}};
  for(int i=0;i<4 && !g_ctx && cca;i++){ int ca[]={0x2091,vers[i][0],0x2092,vers[i][1],0x9126,0x00000001,0x2094,getenv("SWR_GL_DRIVER_DEBUG")?1:0,0}; g_ctx=cca(g_hdc,NULL,ca);
    if(g_ctx){ SYSTEM_INFO si; GetSystemInfo(&si); int nc=(int)si.dwNumberOfProcessors;
      int want=g_opt_shader_threads>0? g_opt_shader_threads : nc/4;
      if(want<2 && g_opt_shader_threads==0) want=2; if(want>8) want=8;
      /* -1: no compile threads, every shader program is made and used on the GL thread. 2026-11-09, two RX 9070 XT
         (driver 26.10.1) crashed in atio6axx.dll 2 s in, right after compile threads handed over loaded programs */
      if(g_opt_shader_threads<0) want=0;
      /* AMD, shader_threads left on automatic: no compile threads. Five reports now (RX 9070 XT, 9060 XT, 7800 XT;
         drivers 26.9.2 to 26.10.2) crash at atio6axx.dll+714047 a moment after the first programs made on the compile
         threads' contexts are used on the main one, on OpenGL and Vulkan output alike. Making and using every program
         on the one context is what shader_threads=-1 was for; on AMD it is now the default. shader_threads=2 (or
         more) asks for the threads back */
      { const unsigned char* (APIENTRY *gstr)(unsigned)=(void*)GetProcAddress(GetModuleHandleA("opengl32.dll"),"glGetString"); const char* ven= gstr? (const char*)gstr(0x1F00 /* GL_VENDOR */) : NULL;
        if(ven && (strstr(ven,"ATI") || strstr(ven,"AMD")) && g_opt_shader_threads==0){ want=0; LOG("shaders: AMD OpenGL driver: no compile threads (shader_threads=2 or more to have them)\n"); } }
      for(g_nwctx=0;g_nwctx<want;g_nwctx++){ g_wctx[g_nwctx]=cca(g_hdc,g_ctx,ca); if(!g_wctx[g_nwctx]) break; }
      { extern int g_gl_workers; g_gl_workers= g_nwctx? g_nwctx : 1; } } }
  wglMakeCurrent(NULL,NULL); wglDeleteContext(tmp);
  if(!g_ctx){ /* also what a second copy of the game, or one started right after a crashed one, gets from the driver */
    fatal("The graphics driver would not create an OpenGL 4.3 context (Windows error %lu).\nIf the game is already running, close it first; otherwise restart the PC or update the GPU driver.",(unsigned long)GetLastError()); return 0; }
  wglMakeCurrent(g_hdc,g_ctx);
  if(g_glwnd && !vkp_init()){
    /* Vulkan unavailable: give the real window the same pixel format and render to it with GL as usual */
    HDC dc=GetDC(g_hwnd); set_pixel_format(dc);
    if(wglMakeCurrent(dc,g_ctx)){ g_hdc=dc; vkp.fallback_window=1; }
    else fatal("Vulkan output failed and the OpenGL fallback could not use the window.\nSet renderer=opengl in the .ini (or pick OpenGL in the launcher)."); }
  SWI si=(SWI)wglGetProcAddress("wglSwapIntervalEXT"); extern int g_opt_vsync; if(si) si(g_opt_vsync?1:0);
  return 1; }

static void* backend_gl_proc_raw(const char* n){
  void* p=(void*)wglGetProcAddress(n);
  if(!p || p==(void*)1 || p==(void*)2 || p==(void*)3 || p==(void*)-1){ static HMODULE gl; if(!gl) gl=LoadLibraryA("opengl32.dll"); p=(void*)GetProcAddress(gl,n); }
  return p; }

void* backend_gl_proc(const char* n){
  if(vkp.on && !strcmp(n,"glBindFramebuffer")) return (void*)vkp_bind_framebuffer;   /* framebuffer 0 = the image Vulkan presents */
  return backend_gl_proc_raw(n); }

void backend_gl_vsync(int on){ SWI si=(SWI)wglGetProcAddress("wglSwapIntervalEXT"); if(si) si(on?1:0); }   /* GL thread */
void backend_gl_swap(void){ if(vkp.on) vkp_swap(); else SwapBuffers(g_hdc); { static int said; if(!said){ said=1; extern void splash_first_swap(void); splash_first_swap(); } } }

int backend_gl_worker_current(void){ int i=__atomic_fetch_add(&g_wnext,1,__ATOMIC_ACQ_REL); return i<g_nwctx && wglMakeCurrent(g_wdc[i]? g_wdc[i] : g_hdc,g_wctx[i]); }

void backend_window_size(int* w, int* h){ *w=g_ww; *h=g_wh; }

void video_present_rgba(const u32* px, int w, int h, int stride){ extern void gpu_gl_present_cpu(const u32*,int,int,int); gpu_gl_present_cpu(px,w,h,stride); }

static i32 axis(u64 b, int neg, int pos){ return ((b>>pos)&1? 32767:0) - ((b>>neg)&1? 32767:0); }

static i32 dz(i32 v){ return (v>-7000 && v<7000)? 0 : v; }


/* Test-only virtual-controller replay. CSV: guest_frame,hex_buttons,lx,ly,rx,ry.
   State holds until the next row. Normal input is untouched when env is unset.
   Frame numbers are present submissions, not wall-clock timestamps. */
typedef struct {u32 frame;u64 buttons;i32 lx,ly,rx,ry;} TestInput;
static TestInput* test_inputs;static u32 test_n,test_i;static int test_loaded,test_replay;
static FILE*test_record;static TestInput test_previous;static int test_recorded;
static void test_input_load(void){
  if(test_loaded)return;test_loaded=1;
  const char*path=getenv("SWR_TEST_SCRIPT");
  if(path&&*path){test_replay=1;FILE*f=fopen(path,"r");char line[256];u32 cap=8192;
    if(!f){WARN("test input: cannot open replay %s\n",path);ExitProcess(2);}
    test_inputs=calloc(cap,sizeof*test_inputs);if(!test_inputs){fclose(f);ExitProcess(2);}
    while(fgets(line,sizeof line,f)){if(line[0]=='#'||line[0]=='\n')continue;TestInput v={0};unsigned long long mask;
      if(sscanf(line,"%u,%llx,%d,%d,%d,%d",&v.frame,&mask,&v.lx,&v.ly,&v.rx,&v.ry)!=6||test_n==cap||(test_n&&v.frame<test_inputs[test_n-1].frame)||v.lx< -32768||v.lx>32767||v.ly< -32768||v.ly>32767||v.rx< -32768||v.rx>32767||v.ry< -32768||v.ry>32767){fclose(f);WARN("test input: invalid replay row\n");ExitProcess(2);}
      v.buttons=(u64)mask;test_inputs[test_n++]=v;
    }fclose(f);if(!test_n||test_inputs[0].frame!=0){WARN("test input: replay must start at frame 0\n");ExitProcess(2);}
    LOG("test input: frame replay active, %u states\n",test_n);
  }
  path=getenv("SWR_TEST_RECORD");if(path&&*path){test_record=fopen(path,"w");if(!test_record)ExitProcess(2);fprintf(test_record,"# guest_frame,buttons,lx,ly,rx,ry\n");}
}
static void test_input_apply(u64*b,i32*lx,i32*ly,i32*rx,i32*ry){
  test_input_load();u32 frame=(u32)g_frames;
  { static const char*vc; static int init; if(!init){ init=1; vc=getenv("SWR_TEST_VKCAP"); }   /* test only: "FRAME,FRAME,...:MODE" asks for a Native Vulkan frame capture at each of those guest frames (1 as F8, 2 as F5) */
    if(vc&&*vc&&*vc!=':'){ char*end; u32 at=(u32)strtoul(vc,&end,10); if(frame>=at){ const char*m=strchr(vc,':'); extern volatile int g_vkcap_req, g_shot8_req; g_vkcap_req= m? atoi(m+1) : 1; g_shot8_req=1;   /* and the OpenGL renderer's F8 */
        if(g_vkcap_req==2){ extern void gpu_gl_dump_rts(void); gpu_gl_dump_rts(); }   /* and its F5 trace of the next frame */
        LOG("test: frame capture asked for at guest frame %u\n",frame); vc= *end==','? end+1 : ""; } } }
  { static const char* e; static int init; if(!init){ init=1; e=getenv("SWR_TEST_MENU_FRAME"); }   /* test only: "FRAME,FRAME,..." presses F1 at each */
    if(e&&*e){ char* end; u32 at=(u32)strtoul(e,&end,10); if(frame>=at){ extern void ov_input_toggle(void); ov_input_toggle(); LOG("test: F1 at guest frame %u\n",frame); e= *end==','? end+1 : ""; } } }
  { static int done; const char*se; if(!done&&(se=getenv("SWR_TEST_SETENV"))&&*se){ u32 at=(u32)strtoul(se,NULL,10); const char*kv=strchr(se,':');   /* test only: "FRAME:NAME=VALUE" sets an env var at that guest frame */
      if(!kv){done=1;} else if(frame>=at){ char k[64]; const char*eq=strchr(kv+1,'='); if(eq&&eq-kv-1<64){ memcpy(k,kv+1,eq-kv-1); k[eq-kv-1]=0; SetEnvironmentVariableA(k,eq+1); { char pe[200]; snprintf(pe,sizeof pe,"%s=%s",k,eq+1); _putenv(pe); } LOG("test: frame %u set %s=%s\n",frame,k,eq+1); } done=1; } } }
  if(test_replay){while(test_i+1<test_n&&test_inputs[test_i+1].frame<=frame)test_i++;TestInput*v=&test_inputs[test_i];
    /* the player takes over a replay by touching the controller or the keys, and the replay carries on three seconds
       after the last touch (its own clock keeps running meanwhile, so it resumes where it would have been) */
    static u64 touched; static int taken; u64 now=plat_ns();
    int touch= *b!=0 || *lx>12000 || *lx< -12000 || *ly>12000 || *ly< -12000 || *rx>12000 || *rx< -12000 || *ry>12000 || *ry< -12000;
    { static int iso=-1; if(iso<0) iso=getenv("SWR_TEST_MOUSE")!=NULL; if(iso) touch=0; }   /* a measured mouse test: no taking over */
    if(touch){ touched=now; if(!taken){ taken=1; LOG("test input: the player took over at guest frame %u\n",frame); } }
    else if(taken && now-touched>3000000000ull){ taken=0; LOG("test input: the replay carries on at guest frame %u\n",frame); }
    if(!taken){*b=v->buttons;*lx=v->lx;*ly=v->ly;*rx=v->rx;*ry=v->ry;}}
  if(test_record&&(!test_recorded||*b!=test_previous.buttons||*lx!=test_previous.lx||*ly!=test_previous.ly||*rx!=test_previous.rx||*ry!=test_previous.ry)){
    fprintf(test_record,"%u,%llx,%d,%d,%d,%d\n",frame,(unsigned long long)*b,*lx,*ly,*rx,*ry);fflush(test_record);
    test_previous=(TestInput){frame,*b,*lx,*ly,*rx,*ry};test_recorded=1;
  }
}

int mouse_aim_button(void){ return 0; }   /* first person: the mouse always looks, no button to hold (mouse_apply) */
/* test only: SWR_TEST_MOUSE="FRAME:DX,DY,BUTTONS;..." adds that movement at that guest frame and holds those buttons
   (hex, 1 left 2 right 4 middle) from there to the next entry */
static LONG g_mtest_btn;   /* the buttons it holds now (mouse_bits) */
static void mouse_test(LONG* dx, LONG* dy){
  static const char* s; static int init; if(!init){ init=1; s=getenv("SWR_TEST_MOUSE"); }
  if(!s) return; extern int g_frames;
  *dx=0; *dy=0;   /* only the movement asked for: the real mouse would spoil a measured turn */
  while(*s){ char* e; long f=strtol(s,&e,10); if(e==s || *e!=':' || g_frames<f) break;
    long x=strtol(e+1,&e,10); if(*e==',') e++; long y=strtol(e,&e,10); if(*e==',') e++; long b=strtol(e,&e,16);
    *dx+=x; *dy+=y; g_mtest_btn=(LONG)b; s= *e==';'? e+1 : e; } }
/* mouse buttons press what the bindings give them, with mouse look on and the menu closed (it uses the mouse itself) */
static u64 mouse_bits(void){
  extern int g_opt_mouse_aim; if(!g_opt_mouse_aim || ov_is_open()) return 0;
  LONG btn=g_mbtn|g_mtest_btn; u64 k=0;
  /* menus (the title, file select, pause, loading): the left button is A and the right one B, so the menus work by
     clicking (2026-11-22: "I should not have to hit E each time"). A menu is when the game's gameplay camera hasn't run
     for 250 ms (svc_hid.c aim_cam_hook) and ZL isn't held: locked onto an enemy the camera stops too, and there the
     buttons must keep shooting */
  /* The scan visor doesn't run that camera: there the right button turned into B, so locking onto a scannable (which is
     what scans it) did nothing (2026-11-23). The aim update (svc_hid.c aim_look_hook) runs there too: play is either */
  { extern volatile unsigned long long g_cam_seen_ns, g_ret_seen_ns; extern u64 g_pad_buttons_now; u64 cs=g_cam_seen_ns, rs=g_ret_seen_ns, now=plat_ns();
    int menu= (!cs || now-cs>250000000ull) && (!rs || now-rs>250000000ull) && !((g_pad_buttons_now>>8)&1);   /* !cs: no gameplay yet (title, file select) */
    { static int was=-1, said; if(menu!=was){ was=menu; if(said<40){ said++; LOG("mouse: clicks %s (camera %s, aim %s)\n",menu? "are A/B (menu)" : "follow the bindings (play)",
        cs? (now-cs<250000000ull? "running" : "stopped") : "not yet",rs? (now-rs<250000000ull? "running" : "stopped") : "not yet"); } } }
    /* Neither runs in the scan visor either (2026-11-23 log: both stopped for 23 s while scanning), so the right button
       is B only before play has started (title, file select); after that it keeps its binding (lock on, which scans).
       Back in the pause menu and the map is B (Space or Backspace) */
    if(menu){
      if(btn&1) k|=1ull<<0;
      if(btn&2) k|= (!cs && !rs)? 1ull<<1 : g_bind_mouse[1];
      for(int i=2;i<5;i++) if(btn>>i&1) k|=g_bind_mouse[i];
      return k; } }
  for(int i=0;i<5;i++) if(btn>>i&1) k|=g_bind_mouse[i];
  /* the game's Pointer scheme shoots with A, not ZR (2026-11-14: left click did nothing there): with the mouse driving
     the motion sensor, a mouse button bound to ZR presses A instead, so the same click fires in both schemes */
  { extern int g_opt_mouse_mode; if(g_opt_mouse_mode==1 && (k>>9&1)) k=(k&~(1ull<<9))|1ull; }
  return k; }
/* Mouse look: mouse speed becomes the right stick (the camera in Prime 4's dual stick scheme), the game's own turn speed
   and acceleration still apply. Full tilt at 3000 counts a second at 100% sensitivity; smoothed over a few polls so the
   stick doesn't flicker between mouse reports; a small minimum tilt so slow aiming clears the game's stick dead zone */
static void mouse_apply(i32* rx, i32* ry){
  extern int g_opt_mouse_aim, g_opt_mouse_sens;
  LONG dx=InterlockedExchange(&g_mdx,0), dy=InterlockedExchange(&g_mdy,0);
  static float vx, vy; static u64 last;
  mouse_test(&dx,&dy);
  if(!g_opt_mouse_aim){ vx=vy=0; last=0; return; }
  u64 now=plat_ns(); float dt= last? (float)((now-last)/1e9) : 0.016f; last=now; if(dt<0.001f) dt=0.001f; if(dt>0.1f) dt=0.1f;
  /* mouse_mode=raw: while the camera's own turn runs (svc_hid.c raw_apply, used in the last 100 ms) the counts go to it,
     1:1, and the stick is left alone. Where it doesn't run, the mouse drives the stick as in stick mode */
  { extern int g_opt_mouse_mode; extern volatile long long g_raw_mx, g_raw_my; extern volatile unsigned long long g_raw_used_ns;
    /* while ZL (lock-on) is held the mouse moves the game's free-aim reticle, which reads the stick: locked onto an
       enemy the camera turn stops anyway, and in a lock without a target (strafing) the camera ignores a turn, so the
       raw counts did nothing there (2026-11-22, the player's report) */
    extern u64 g_pad_buttons_now; int locking= (g_pad_buttons_now>>8)&1;
    if(locking && g_opt_mouse_mode==2){ __atomic_store_n(&g_raw_mx,0,__ATOMIC_RELAXED); __atomic_store_n(&g_raw_my,0,__ATOMIC_RELAXED);
      /* the reticle itself, 1:1 like the camera (svc_hid.c aim_look_hook), while the aim update runs; else the stick */
      extern volatile long long g_ret_mx, g_ret_my; extern volatile unsigned long long g_ret_seen_ns;
      if(g_ret_seen_ns && now-g_ret_seen_ns<100000000ull){
        if(dx||dy){ __atomic_fetch_add(&g_ret_mx,(long long)dx,__ATOMIC_RELAXED); __atomic_fetch_add(&g_ret_my,(long long)dy,__ATOMIC_RELAXED); }
        vx=vy=0; return; } }
    if(g_opt_mouse_mode==2 && !locking && g_raw_used_ns && now-g_raw_used_ns<100000000ull){
      if(dx||dy){ __atomic_fetch_add(&g_raw_mx,(long long)dx,__ATOMIC_RELAXED); __atomic_fetch_add(&g_raw_my,(long long)dy,__ATOMIC_RELAXED); }
      static int said; if(!said){ said=1; LOG("input: raw mouse aim in use (the mouse turns the camera itself)\n"); }
      vx=vy=0; return; } }
  { /* mouse_mode=pointer: the mouse turns the emulated controller instead, for the game's Pointer control scheme (aim with
       motion): 40000 counts for a full turn at 100% (8000 crossed the screen in a twentieth of an inch at 16000 DPI, since
       pointer aiming spans only about 40 degrees, 2026-11-14) */
    /* The angle moved, not a speed: the HID update makes the speed over its own interval (svc_hid.c). A speed of
       counts / time since the last poll blew up when two polls came 1 ms apart and was then held for the whole frame: a
       slight move spun the view (2026-11-13). Right turned left: yaw is + for a move right */
    extern int g_opt_mouse_mode; extern volatile float g_motion_acc[3]; extern volatile long long g_motion_pend_u[3]; extern volatile unsigned long long g_motion_mouse_ns;
    if(g_opt_mouse_mode==1){ double k=(double)g_opt_mouse_sens/100.0/40000.0*1e6; static int said; if(!said){ said=1; LOG("input: mouse drives the motion sensor (Pointer mode)\n"); }
      if(dx||dy){ __atomic_fetch_add(&g_motion_pend_u[0],(long long)((double)dy*k),__ATOMIC_RELAXED);   /* mouse up turned the gun down (2026-11-14) */ __atomic_fetch_add(&g_motion_pend_u[2],(long long)((double)dx*k),__ATOMIC_RELAXED); }
      if(g_motion_acc[2]==0) g_motion_acc[2]=-1.0f; g_motion_mouse_ns=now; vx=vy=0; (void)dt; return; } }
  float s=(float)g_opt_mouse_sens/100.0f/3000.0f;
  /* The stick can't turn the camera faster than the game's own full-tilt speed, so a fast flick used to lose
     everything above it and a higher sensitivity changed nothing (issue 10: "slow no matter what it is set to"). The
     movement is now owed instead of dropped: what a poll can't turn stays for the next ones, up to 0.3 s of full
     tilt, so the camera ends up where the mouse went and the sensitivity scales that distance */
  static float owed_x, owed_y;
  { float mx=(float)dx*s, my=-(float)dy*s;   /* in seconds of full tilt; screen y is down, the stick's up */
    /* stop means stop: a turn back drops what was owed the other way, and once the mouse rests only a couple of
       frames' worth is left to turn (the 0.3 s carried on after a flick and overshot the target) */
    if((mx>0 && owed_x<0) || (mx<0 && owed_x>0)) owed_x=0;
    if((my>0 && owed_y<0) || (my<0 && owed_y>0)) owed_y=0;
    owed_x+=mx; owed_y+=my;
    float cap= dx||dy? 0.15f : 0.03f, om=sqrtf(owed_x*owed_x+owed_y*owed_y);
    if(om>cap){ owed_x*=cap/om; owed_y*=cap/om; } }
  float tx=owed_x/dt, ty=owed_y/dt;
  { float tm=sqrtf(tx*tx+ty*ty); if(tm>1.0f){ tx/=tm; ty/=tm; } }
  owed_x-=tx*dt; owed_y-=ty*dt;
  float a=dt/(dt+0.012f); vx+=(tx-vx)*a; vy+=(ty-vy)*a;
  float m=sqrtf(vx*vx+vy*vy);
  if(m<0.01f){ vx=vy=0; return; }   /* stopped: a controller's stick (or none) goes through */
  if(m>1.0f){ vx/=m; vy/=m; m=1.0f; }
  { float out=0.16f+0.84f*m; *rx=(i32)(vx/m*out*32767.0f); *ry=(i32)(vy/m*out*32767.0f); }
  { static int said; if(!said){ said=1; LOG("input: mouse look in use\n"); } } }
/* mouse look captures the cursor in the window while the game has focus and the menu is closed */
static void mouse_capture(int want){ static int on; static u64 last; u64 now=plat_ns();
  if(want){ if(!on || now-last>250000000ull){ RECT c; GetClientRect(g_hwnd,&c); MapWindowPoints(g_hwnd,NULL,(POINT*)&c,2); ClipCursor(&c); on=1; last=now; } }
  else if(on){ ClipCursor(NULL); on=0; } }

#ifdef SWR_DEVTOOLS
#include "local/watch_dev.inc"   /* developer tool: hardware watchpoints (not in the repository) */
#else
void wp_arm(u64 guest){ (void)guest; }
void wp_arm_rw(u64 guest){ (void)guest; }
static void wp_tick(void){}
#endif
void video_poll(void){
  wp_tick();
  u64 k=keys_bits()|keys_tapped|mouse_bits(), b=0;keys_tapped=0;
  { static int iso=-1; if(iso<0) iso=getenv("SWR_TEST_MOUSE")!=NULL; if(iso) k=mouse_bits(); }   /* test only: and no keyboard */
  i32 lx=axis(k,40,42), ly=axis(k,43,41), rx=axis(k,44,46), ry=axis(k,47,45);
  int sdl_on=sdl_poll(&b,&lx,&ly,&rx,&ry);
  extern int g_opt_ctrl_api;
  { static int seen; if(sdl_on && !(seen&1) && (b&0xFFFF)){ seen|=1; LOG("input: first button press seen through SDL2\n"); } }
  if(xget && (!sdl_on || g_opt_ctrl_api!=1)){   /* auto: XInput pads also read directly, so they work even if SDL misses them */
    for(DWORD i=0;i<4;i++){ XST s; if((xget_ex? xget_ex : xget)(i,&s)) continue; XGP* g=&s.Gamepad; WORD x=g->wButtons; if(x&0x0400) b|=PAD_HOME;
      /* map by position like a Switch pad: A right (xbox B), B bottom (xbox A), X top, Y left */
      if(x&0x2000) b|=1<<0; if(x&0x1000) b|=1<<1; if(x&0x8000) b|=1<<2; if(x&0x4000) b|=1<<3;
      if(x&0x0040) b|=1<<4; if(x&0x0080) b|=1<<5; if(x&0x0100) b|=1<<6; if(x&0x0200) b|=1<<7;
      if(g->bLeftTrigger>60) b|=1<<8; if(g->bRightTrigger>60) b|=1<<9;
      if(x&0x0010) b|=1<<10; if(x&0x0020) b|=1<<11;
      if(x&0x0004) b|=1<<12; if(x&0x0001) b|=1<<13; if(x&0x0008) b|=1<<14; if(x&0x0002) b|=1<<15;
      if(!lx&&!ly){ lx=dz(g->sThumbLX); ly=dz(g->sThumbLY); } if(!rx&&!ry){ rx=dz(g->sThumbRX); ry=dz(g->sThumbRY); }
      { static int xseen; if(!xseen && x){ xseen=1; LOG("input: first button press seen through XInput (pad %lu)\n",(unsigned long)i); } }
      g_xpad=(int)i;
      break; }
  }
  u64 phys=b; i32 plx=lx, ply=ly; b&=~PAD_HOME;
  b=swr_pad_remap(b)|(k&0xFFFFull);
  /* stick-as-button bits 16..23 */
  if(lx<-16000) b|=1ull<<16; if(ly>16000) b|=1ull<<17; if(lx>16000) b|=1ull<<18; if(ly<-16000) b|=1ull<<19;
  if(rx<-16000) b|=1ull<<20; if(ry>16000) b|=1ull<<21; if(rx>16000) b|=1ull<<22; if(ry<-16000) b|=1ull<<23;
  if(g_script[0]){ /* test input like the X11 backend: "ms:hex,ms:hex,..." holds those buttons for 300 ms */
    u64 el=(plat_ns()-g_start)/1000000ull; const char* p=g_script;
    while(*p){ u64 t=strtoull(p,(char**)&p,10); if(*p!=':') break; p++; u64 m=strtoull(p,(char**)&p,16); if(el>=t && el<t+300){ b|=m; if(m&(1ull<<16))lx=-32767; if(m&(1ull<<18))lx=32767; if(m&(1ull<<17))ly=32767; if(m&(1ull<<19))ly=-32767; if(m&(1ull<<20))rx=-32767; if(m&(1ull<<22))rx=32767; if(m&(1ull<<21))ry=32767; if(m&(1ull<<23))ry=-32767; } if(*p==',') p++; } }
  test_input_apply(&b,&lx,&ly,&rx,&ry);
  if(test_replay){ phys=b; plx=lx; ply=ly; }   /* tests drive the menu with the replayed buttons */
  { extern int ov_pad(unsigned long long phys, int lx, int ly);   /* beyond_ui/ov.cpp: 1 = the menu has the controller */
    if(ov_pad(phys,plx,ply)){ b=0; lx=ly=rx=ry=0; } }
  { extern int g_opt_mouse_aim; int menu=ov_is_open(); if(!menu) mouse_apply(&rx,&ry);   /* the menu uses the mouse itself while open */
    mouse_capture(!menu && g_opt_mouse_aim && GetForegroundWindow()==g_hwnd);
    /* G: the lasso key (bind_lasso). The lasso is the left stick click and the pull a yank up: press G to click (120 ms),
       keep holding past 300 ms to yank: both sticks up and the controller tilted up, since it isn't known which of those
       the game reads. R is a plain left stick click (bind_lstick), W and the mouse work for the yank as well */
    { static u64 g0; int g=!menu && ((k>>48)&1); u64 now=plat_ns();
      if(!g) g0=0; else { if(!g0) g0=now; u64 held=now-g0;
        if(held<120000000ull) b|=1ull<<4;
        else if(held>300000000ull){ extern volatile float g_motion_gyro[3]; extern volatile unsigned long long g_motion_ns; ly=32767; ry=32767; g_motion_gyro[0]=1.0f; g_motion_gyro[1]=0; g_motion_gyro[2]=0; g_motion_ns=now; }
        static int said; if(!said){ said=1; LOG("input: lasso key used\n"); } } } }
  { /* rumble (svc_hid.c hid_rumble_get) to the pads input comes from: on a change, else refreshed every 100 ms
       (SDL's rumble runs for the duration given, so it stops by itself when the game stops sending) */
    extern void hid_rumble_get(float*,float*); float lo, hi; hid_rumble_get(&lo,&hi);
    static unsigned short plo=1, phi=1; static u64 last; u64 now=plat_ns();
    unsigned short ulo=(unsigned short)(lo*65535.0f), uhi=(unsigned short)(hi*65535.0f);
    if(ulo!=plo || uhi!=phi || ((ulo||uhi) && now-last>100000000ull)){ plo=ulo; phi=uhi; last=now;
      extern int g_opt_ctrl_index;
      int refused=0;
      if(sdl_ok && sdl_gcrumble){ int first= g_opt_ctrl_index>0? g_opt_ctrl_index-1 : 0, lastp= g_opt_ctrl_index>0? g_opt_ctrl_index : sdl_npad;
        for(int i=first;i<lastp && i<sdl_npad;i++){ int rc=sdl_gcrumble(sdl_pad[i],ulo,uhi,ulo||uhi? 250 : 0);
          if(rc!=0 && (ulo||uhi)){ refused=1; static void* said[8]; static int ns; int k=0; for(;k<ns;k++) if(said[k]==sdl_pad[i]) break;
            if(k==ns && ns<8){ said[ns++]=sdl_pad[i]; LOG("input: %s refused rumble through SDL (its mode may not support it): trying XInput too\n",sdl_gcname(sdl_pad[i])? sdl_gcname(sdl_pad[i]) : "a controller"); } } } }
      { static int said; if(!said && (ulo||uhi)){ said=1; LOG("input: first rumble sent to the controller (%u low / %u high of 65535)\n",ulo,uhi); } }
      /* the XInput pad input came from; when SDL refused (a pad in a mode SDL can't rumble, e.g. some third-party pads
         seen as a Switch Pro Controller), every connected XInput pad */
      if(xset && g_xpad>=0){ XVIB v={ulo,uhi}; xset((DWORD)g_xpad,&v); }
      else if(xset && refused){ XVIB v={ulo,uhi}; for(DWORD xi=0;xi<4;xi++) xset(xi,&v); } } }
  g_pad.buttons=b; g_pad.lx=lx; g_pad.ly=ly; g_pad.rx=rx; g_pad.ry=ry;
}

void backend_test_guest_start(void){if(g_script[0]&&getenv("SWR_SCRIPT_GUEST_CLOCK"))g_start=plat_ns();}

void frontend_frame(void){
  extern u64 gpu_gl_screenshot(const char* path);
  if(g_script[0]){
    static int configured;static const char*times;static const char*prefix;static u64 next;
    if(!configured){configured=1;times=getenv("SWR_TEST_CAPTURE_MS");prefix=getenv("SWR_TEST_CAPTURE_PREFIX");if(times&&prefix)next=strtoull(times,(char**)&times,10);else times=NULL;}
    u64 elapsed=(plat_ns()-g_start)/1000000ull;
    if(times&&next&&elapsed>=next){char path[240];snprintf(path,sizeof path,"%s-%llu",prefix,(unsigned long long)next);
      LOG("test capture: due=%llu elapsed=%llu ns=%llu\n",(unsigned long long)next,(unsigned long long)elapsed,(unsigned long long)plat_ns());gpu_gl_screenshot(path);
      if(*times==','){times++;next=strtoull(times,(char**)&times,10);}else{times=NULL;next=0;}
    }
  }


  if(getenv("SWR_TEST_SCRIPT")){
    static int configured;static const char*times;static const char*prefix;static u64 next;
    if(!configured){configured=1;times=getenv("SWR_TEST_CAPTURE_FRAMES");prefix=getenv("SWR_TEST_CAPTURE_PREFIX");if(times&&prefix)next=strtoull(times,(char**)&times,10);else times=NULL;}
    if(times&&next&&(u64)g_frames>=next){char path[1024];snprintf(path,sizeof path,"%s-f%llu",prefix,(unsigned long long)next);
      LOG("test capture: requested_frame=%llu actual_frame=%d ns=%llu\n",(unsigned long long)next,g_frames,(unsigned long long)plat_ns());gpu_gl_screenshot(path);
      if(*times==','){times++;next=strtoull(times,(char**)&times,10);}else{times=NULL;next=0;}
    }

    {static int changed;const char*target=getenv("SWR_TEST_FPS_AFTER_LOAD");
      if(target&&!changed&&g_frames>=2300){int fps=atoi(target);if(fps!=0&&fps!=60&&fps!=120&&fps!=240){WARN("test FPS: invalid target\n");ExitProcess(2);}
        changed=1;g_opt_fps=fps;LOG("test FPS: selected=%d frame=%d ns=%llu\n",fps,g_frames,(unsigned long long)plat_ns());
      }
    }
    static u64 heartbeat;u64 now=plat_ns();if(!heartbeat||now-heartbeat>=1000000000ull){heartbeat=now;LOG("test heartbeat: frame=%d fps_limit=%d ns=%llu\n",g_frames,g_opt_fps,(unsigned long long)now);}
    /* SWR_TEST_CRASH_FRAME=N: a crash inside a C-library DLL on this runtime thread (tests the crash report) */
    { const char*cr=getenv("SWR_TEST_CRASH_FRAME"); if(cr&&(u64)g_frames>=strtoull(cr,NULL,10)){ void*(*volatile ms)(void*,int,size_t)=memset; ms((void*)(uintptr_t)0x10,0,16); } }
    const char*stop=getenv("SWR_TEST_EXIT_FRAME");if(stop&&(u64)g_frames>=strtoull(stop,NULL,10)){LOG("test complete: frame=%d\n",g_frames);extern void save_hints(void);save_hints();if(getenv("SWR_VK_RECIPES_RECORD")){extern void snxvk_exit(void);snxvk_exit();}log_flush();fflush(NULL);{extern void plat_prof_quiesce(void);plat_prof_quiesce();}ExitProcess(0);}
  }

  { extern char g_test_shot[64]; if(g_test_shot[0]){ char p[MAX_PATH]; CreateDirectoryA("captures",NULL); snprintf(p,sizeof p,"captures/aimtest_%s",g_test_shot); g_test_shot[0]=0; gpu_gl_screenshot(p); } }   /* svc_hid.c's automated aim tests */
  if(g_shot_req){ g_shot_req=0; char p[MAX_PATH]; SYSTEMTIME t; GetLocalTime(&t); CreateDirectoryA("captures",NULL);
    snprintf(p,sizeof p,"captures/screenshot_%04d%02d%02d_%02d%02d%02d",t.wYear,t.wMonth,t.wDay,t.wHour,t.wMinute,t.wSecond); gpu_gl_screenshot(p); }
  if(g_seconds && plat_ns()-g_start>=(u64)g_seconds*1000000000ull){
    u64 h=gpu_gl_screenshot(g_shot[0]? g_shot : NULL); fprintf(stderr,"\nframes=%d hash=%016llx\n",g_frames,(unsigned long long)h);
    extern void save_hints(void); save_hints(); { extern void gpu_gl_rec_finish(void); gpu_gl_rec_finish(); } log_flush(); fflush(NULL); { extern void plat_prof_quiesce(void); plat_prof_quiesce(); } ExitProcess(0); }
}

int backend_glq_ok(void){ return 1; }   /* GL calls go through glq */

#include "shader_helper.inc"
