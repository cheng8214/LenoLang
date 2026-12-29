/* macOS native titlebar + backingScaleFactor helpers.
   Build into sdl3_native.dylib on macOS. objc_msgSend is declared with a fixed
   signature here; do not declare it variadic on Darwin ARM64. */
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef void* id; typedef void* SEL;
static int l3_mac_titlebar_apply(void* sdlwin){
  /* SDL 已被主程序加载：先在全局符号表里找，找不到再按同目录加载 */
  unsigned (*getprops)(void*)=dlsym((void*)-2,"SDL_GetWindowProperties");
  void* (*getptr)(unsigned,const char*,void*)=dlsym((void*)-2,"SDL_GetPointerProperty");
  if(!getprops||!getptr){
    void* sdl=dlopen("@loader_path/SDL3.dylib",1);
    if(!sdl) sdl=dlopen("SDL3.dylib",1);
    if(!sdl) sdl=dlopen("mac/SDL3.dylib",1);
    if(!sdl){ printf("[titlebar] SDL3 load FAIL\n"); fflush(stdout); return 0; }
    getprops=dlsym(sdl,"SDL_GetWindowProperties");
    getptr=dlsym(sdl,"SDL_GetPointerProperty");
  }
  if(!getprops||!getptr) return 0;
  id win=getptr(getprops(sdlwin),"SDL.window.cocoa.window",0);
  if(!win) return 0;
  void* objc=dlopen("/usr/lib/libobjc.A.dylib",1); if(!objc) return 0;
  SEL (*sel)(const char*)=dlsym(objc,"sel_registerName");
  id (*msg)(id,SEL,id)=dlsym(objc,"objc_msgSend");
  if(!sel||!msg) return 0;
  { int (*setmin)(void*,int,int)=dlsym((void*)-2,"SDL_SetWindowMinimumSize");
    int (*getsize)(void*,int*,int*)=dlsym((void*)-2,"SDL_GetWindowSize");
    int ww=0,hh=0; if(getsize) getsize(sdlwin,&ww,&hh);
    if(setmin && (ww>=1000||hh>560)) setmin(sdlwin,1050,620); }
  long mask=(long)msg(win,sel("styleMask"),0);
  /* reapply-guard: fullscreen 中不插手；已是 fullSize 直接返回 */
  if(mask & (1<<14)) return 1;
  /* fullSize 也重套：退出全屏后样式会被刷回 */
  typedef struct { double x,y,w,h; } TbRect;
  void (*stret)(void*,id,SEL)=dlsym(objc,"objc_msgSend_stret");
  static int tb_first = 1;
  TbRect tb_before = {0,0,0,0};
  if(stret) stret(&tb_before,win,sel("frame"));
  mask |= (1<<15); /* fullSizeContentView */
  mask |= (1<<0)|(1<<1)|(1<<2)|(1<<3); /* titled closable miniaturizable resizable */
  { int (*getsize2)(void*,int*,int*)=dlsym((void*)-2,"SDL_GetWindowSize");
    int ww2=0,hh2=0; if(getsize2) getsize2(sdlwin,&ww2,&hh2);
    if(ww2>0 && ww2<1000 && hh2<=560) mask &= ~((1<<2)|(1<<3)); /* 对话框只留关闭钮 */ }
  msg(win,sel("setStyleMask:"),(id)mask);
  { int (*getsize3)(void*,int*,int*)=dlsym((void*)-2,"SDL_GetWindowSize");
    int ww3=0,hh3=0; if(getsize3) getsize3(sdlwin,&ww3,&hh3);
    if(ww3>0 && ww3<1000 && hh3<=560){
      id b1=msg(win,sel("standardWindowButton:"),(id)1);
      id b2=msg(win,sel("standardWindowButton:"),(id)2);
      if(b1) msg(b1,sel("setHidden:"),(id)1);
      if(b2) msg(b2,sel("setHidden:"),(id)1);
    } }
  msg(win,sel("setTitleVisibility:"),(id)1);
  msg(win,sel("makeKeyAndOrderFront:"),0);
  msg(win,sel("setMovable:"),(id)1); /* 拖动/双击交给 SDL 标题栏 */
  msg(win,sel("setTitlebarAppearsTransparent:"),(id)1);
  msg(win,sel("setTitlebarSeparatorStyle:"),(id)0);
  msg(win,sel("setAnimationBehavior:"),(id)2); /* NSWindowAnimationBehaviorNone: 放大/还原不走动画 */
  { void* cls=((id(*)(const char*))dlsym(objc,"objc_getClass"))("NSColor");
    id c=((id(*)(id,SEL,double,double,double,double))msg)(cls,sel("colorWithCalibratedRed:green:blue:alpha:"),0.91,0.91,0.93,1.0);
    msg(win,sel("setBackgroundColor:"),c); }
  /* 全屏退出后重应用会让窗口高度少一个标题栏高，补回来（首次应用不补） */
  if(stret && !tb_first && !(long)msg(win,sel("isZoomed"),0)){
    TbRect tb_after; stret(&tb_after,win,sel("frame"));
    if(tb_after.h < tb_before.h - 1){
      tb_after.y -= (tb_before.h - tb_after.h);
      tb_after.h = tb_before.h;
      ((void(*)(id,SEL,TbRect,long,long))msg)(win,sel("setFrame:display:animate:"),tb_after,1,0);
    }
  }
  tb_first = 0;
  return 1;
}

typedef struct { double x,y,w,h; } L3Rect2;
static L3Rect2 l3_saved_frame; static int l3_has_saved = 0;
int l3_mac_zoom(void* sdlwin){
  unsigned (*getprops)(void*)=dlsym((void*)-2,"SDL_GetWindowProperties");
  void* (*getptr)(unsigned,const char*,void*)=dlsym((void*)-2,"SDL_GetPointerProperty");
  if(!getprops||!getptr) return 0;
  id win=getptr(getprops(sdlwin),"SDL.window.cocoa.window",0);
  if(!win) return 0;
  void* objc=dlopen("/usr/lib/libobjc.A.dylib",1); if(!objc) return 0;
  SEL (*sel)(const char*)=dlsym(objc,"sel_registerName");
  id (*msg)(id,SEL,id)=dlsym(objc,"objc_msgSend");
  void (*stret)(void*,id,SEL)=dlsym(objc,"objc_msgSend_stret");
  if(!sel||!msg||!stret) return 0;
  long zoomed=(long)msg(win,sel("isZoomed"),0);
  if(zoomed && l3_has_saved){
    ((void(*)(id,SEL,L3Rect2,long,long))msg)(win,sel("setFrame:display:animate:"),l3_saved_frame,1,0);
    l3_has_saved=0;
    return 1;
  }
  if(zoomed){ msg(win,sel("zoom:"),0); return 1; }
  stret(&l3_saved_frame,win,sel("frame"));
  id screen=msg(win,sel("screen"),0);
  L3Rect2 vf; stret(&vf,screen,sel("visibleFrame"));
  ((void(*)(id,SEL,L3Rect2,long,long))msg)(win,sel("setFrame:display:animate:"),vf,1,0);
  l3_has_saved=1;
  return 1;
}

/* macOS 27: setStyleMask during window creation traps in _titlebarHeight.
   Defer to next main-runloop turn, after window is shown. */
static void l3_titlebar_async_cb(void* ctx){
  void* w = *(void**)ctx;
  free(ctx);
  l3_mac_titlebar_apply(w);
}
int l3_mac_titlebar(void* sdlwin){
  void* q = dlsym((void*)-2, "_dispatch_main_q");
  void (*async_f)(void*, void*, void (*)(void*)) =
    dlsym((void*)-2, "dispatch_async_f");
  if(!q || !async_f) return l3_mac_titlebar_apply(sdlwin);
  void** ctx = malloc(sizeof(void*));
  if(!ctx) return 0;
  *ctx = sdlwin;
  async_f(q, ctx, l3_titlebar_async_cb);
  return 1;
}


int l3_mac_scale100(void* sdlwin){
  unsigned (*getprops)(void*)=dlsym((void*)-2,"SDL_GetWindowProperties");
  void* (*getptr)(unsigned,const char*,void*)=dlsym((void*)-2,"SDL_GetPointerProperty");
  if(!getprops||!getptr) return 100;
  void* win=getptr(getprops(sdlwin),"SDL.window.cocoa.window",0);
  if(!win) return 100;
  void* objc=dlopen("/usr/lib/libobjc.A.dylib",1); if(!objc) return 100;
  SEL (*sel)(const char*)=dlsym(objc,"sel_registerName");
  double (*msgd)(id,SEL)=dlsym(objc,"objc_msgSend");
  if(!sel||!msgd) return 100;
  double s=msgd(win,sel("backingScaleFactor"));
  if(s<0.5||s>4.0) return 100;
  return (int)(s*100.0+0.5);
}
