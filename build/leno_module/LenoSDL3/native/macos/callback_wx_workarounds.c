/* macOS ARM64 callback/W^X workarounds: NSOpenPanel runModal and native curl collection.
   Build into sdl3_native.dylib on macOS. */
#include <dlfcn.h>
#include <stdlib.h>
#include <string.h>
typedef void* id; typedef void* SEL;
int l3_pick_folder(char* out, int cap){
  void* objc = dlopen("/usr/lib/libobjc.A.dylib",1); if(!objc) return 0;
  SEL (*sel)(const char*) = dlsym(objc,"sel_registerName");
  id (*msg)(id,SEL,id) = dlsym(objc,"objc_msgSend");
  id (*getcls)(const char*) = dlsym(objc,"objc_getClass");
  if(!sel||!msg||!getcls) return 0;
  id panel = msg(getcls("NSOpenPanel"), sel("openPanel"), 0);
  if(!panel) return 0;
  msg(panel, sel("setCanChooseDirectories:"), (id)1);
  msg(panel, sel("setCanChooseFiles:"), (id)0);
  msg(panel, sel("setAllowsMultipleSelection:"), (id)0);
  long r = (long)msg(panel, sel("runModal"), 0);
  if(r != 1) return 0;
  id url = msg(panel, sel("URL"), 0);
  id path = url ? msg(url, sel("path"), 0) : 0;
  const char* s = path ? (const char*)msg(path, sel("UTF8String"), 0) : 0;
  if(!s) return 0;
  strncpy(out, s, cap-1); out[cap-1]=0;
  return 1;
}

static __thread char* l3_body=0; static __thread long l3_body_len=0, l3_body_cap=0;
static __thread char* l3_hdr=0; static __thread long l3_hdr_len=0, l3_hdr_cap=0;
static long l3_append(char** buf,long* len,long* cap,const char* data,long n){
  if(*len+n+1>*cap){ long nc=(*cap?*cap*2:65536); while(nc<*len+n+1) nc*=2;
    *buf=realloc(*buf,nc); if(!*buf) return 0; *cap=nc; }
  memcpy(*buf+*len,data,n); *len+=n; (*buf)[*len]=0; return n;
}
static long l3_write_cb(void* data,long sz,long nm,void* ud){ return l3_append(&l3_body,&l3_body_len,&l3_body_cap,data,sz*nm); }
static long l3_hdr_cb(void* data,long sz,long nm,void* ud){ return l3_append(&l3_hdr,&l3_hdr_len,&l3_hdr_cap,data,sz*nm); }
static void* l3_open_curl(void){
  const char* env=getenv("LENO_CURL_LIB");
  void* c=0;
  if(env && *env) c=dlopen(env,1);
  if(!c) c=dlopen("@loader_path/libcurl.dylib",1);
  if(!c) c=dlopen("@rpath/libcurl.dylib",1);
  if(!c) c=dlopen("libcurl.dylib",1);
  if(!c) c=dlopen("/usr/lib/libcurl.4.dylib",1);
  return c;
}
int l3_curl_perform_collect(void* h){
  void* c=l3_open_curl(); if(!c) return -1;
  typedef int (*setopt_fn)(void*,int,...);
  setopt_fn setopt=dlsym(c,"curl_easy_setopt");
  int (*perform)(void*)=dlsym(c,"curl_easy_perform");
  if(!setopt||!perform) return -1;
  l3_body_len=0; if(l3_body) l3_body[0]=0;
  l3_hdr_len=0; if(l3_hdr) l3_hdr[0]=0;
  setopt(h,20011,(void*)l3_write_cb);
  setopt(h,20079,(void*)l3_hdr_cb);
  setopt(h,10001,(void*)0);
  setopt(h,10029,(void*)0);
  return perform(h);
}
int l3_curl_last_body(char* out,int cap){
  if(!l3_body||cap<=0) return 0;
  long n=l3_body_len<cap-1?l3_body_len:cap-1;
  memcpy(out,l3_body,n); out[n]=0; return (int)l3_body_len;
}
int l3_curl_last_headers(char* out,int cap){
  if(!l3_hdr||cap<=0) return 0;
  long n=l3_hdr_len<cap-1?l3_hdr_len:cap-1;
  memcpy(out,l3_hdr,n); out[n]=0; return (int)l3_hdr_len;
}

