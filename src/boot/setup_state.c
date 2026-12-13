#include "setup_state.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum { eula_size = 0x30, max_eulas = 1024, max_jpeg = 128*1024 };
static const u8 magic[8] = {'S','W','O','S','S','E','T',2};

bool setup_state_end_message(const u8 *p,size_t n) {
    const u8 end_home[]={'S','A','M','S',1,0,0,0,28,0,0,0};
    return p && n==0x800 && !memcmp(p,end_home,sizeof(end_home));
}

bool setup_state_is_complete(const LoaderProbe *p) {
    return p->program.title_id==STARTER_TITLE_ID && p->setup_end_requested &&
           (p->initial_launch_settings[0]&1);
}

char *setup_state_path(void) {
    const char *override=getenv("SWITCHOS_SETUP_STATE");
    if (override) return *override ? strdup(override) : NULL;
    const char *root=getenv("HOME");
    if (!root || !*root) return NULL;
#ifdef __APPLE__
    const char *suffix="/Library/Application Support/SwitchOS Emulator/setup.bin";
#else
    const char *xdg=getenv("XDG_DATA_HOME");
    const char *suffix="/.local/share/SwitchOS Emulator/setup.bin";
    if (xdg && *xdg=='/') { root=xdg; suffix="/SwitchOS Emulator/setup.bin"; }
#endif
    size_t size=strlen(root)+strlen(suffix)+1;
    char *path=malloc(size);
    if (path) snprintf(path,size,"%s%s",root,suffix);
    return path;
}

/* Fixed-width little-endian fields. The final FNV-1a checksum rejects incomplete
   or damaged saves before any live settings are changed. */
typedef struct { FILE *file; u32 checksum; bool writing, ok; } StateIO;
static void field(StateIO *io,void *data,size_t n) {
    if (!io->ok || !n) return;
    if (!data) { io->ok=false; return; }
    size_t done=io->writing ? fwrite(data,1,n,io->file) : fread(data,1,n,io->file);
    if (done!=n) { io->ok=false; return; }
    for (size_t i=0;i<n;i++) io->checksum=(io->checksum ^ ((u8 *)data)[i])*16777619u;
}
static u64 integer(StateIO *io,u64 value,unsigned n) {
    u8 bytes[8]={0};
    for (unsigned i=0;i<n;i++) bytes[i]=(u8)(value>>(8*i));
    field(io,bytes,n);
    value=0;
    for (unsigned i=0;i<n;i++) value|=(u64)bytes[i]<<(8*i);
    return value;
}

/* Only the listed settings are serialized; runtime handles and guest pointers
   belong to the current Horizon instance. */
typedef struct {
    u64 language;
    u32 region, keyboard, flags, color, sleep[3];
    char location[36];
    u8 initial[32], device_nickname[0x80];
    u32 eula_count;
    u8 *eulas;
    SetupProfiles profiles;
} SavedSetup;

static bool exchange(StateIO *io,SavedSetup *v) {
    u8 id[8];
    memcpy(id,magic,8);
    field(io,id,8);
    if (!io->ok || memcmp(id,magic,7) || (id[7]!=1 && id[7]!=magic[7])) return false;
    v->language=integer(io,v->language,8);
    v->region=(u32)integer(io,v->region,4);
    v->keyboard=(u32)integer(io,v->keyboard,4);
    v->flags=(u32)integer(io,v->flags,4);
    v->color=(u32)integer(io,v->color,4);
    for (int i=0;i<3;i++) v->sleep[i]=(u32)integer(io,v->sleep[i],4);
    field(io,v->location,sizeof(v->location));
    field(io,v->initial,sizeof(v->initial));
    v->eula_count=(u32)integer(io,v->eula_count,4);
    if (!io->ok || !(v->initial[0]&1) || !v->language || v->region>5 ||
        !memchr(v->location,0,sizeof(v->location)) || v->eula_count>max_eulas) return false;
    size_t bytes=(size_t)v->eula_count*eula_size;
    if (!io->writing && bytes) v->eulas=malloc(bytes);
    field(io,v->eulas,bytes);
    v->profiles.count=(u32)integer(io,v->profiles.count,4);
    if (!io->ok || v->profiles.count>SETUP_MAX_PROFILES) return false;
    const u8 empty_uid[16]={0};
    for (unsigned i=0;i<v->profiles.count;i++) {
        SetupProfile *user=&v->profiles.entries[i];
        field(io,user->uid,16);
        user->edited_at=integer(io,user->edited_at,8);
        field(io,user->nickname,sizeof(user->nickname));
        user->avatar=(unsigned)integer(io,user->avatar,4);
        user->jpeg_size=(size_t)integer(io,user->jpeg_size,4);
        if (!io->ok || !memcmp(user->uid,empty_uid,16) ||
            !memchr(user->nickname,0,sizeof(user->nickname)) || user->jpeg_size>max_jpeg) return false;
        for (unsigned j=0;j<i;j++) if (!memcmp(user->uid,v->profiles.entries[j].uid,16)) return false;
        if (!io->writing && user->jpeg_size) user->jpeg=malloc(user->jpeg_size);
        field(io,user->jpeg,user->jpeg_size);
    }
    if (id[7]>=2) {
        field(io,v->device_nickname,sizeof(v->device_nickname));
        if (!memchr(v->device_nickname,0,sizeof(v->device_nickname))) return false;
    } else {
        memcpy(v->device_nickname,"Switch",sizeof("Switch"));
    }
    u32 check=io->checksum;
    u32 recorded=(u32)integer(io,check,4);
    return io->ok && recorded==check && (io->writing || (fgetc(io->file)==EOF && !ferror(io->file)));
}

bool setup_state_load(const char *path,LoaderProbe *p) {
    FILE *f=path ? fopen(path,"rb") : NULL;
    if (!f) return false;
    StateIO io={.file=f,.checksum=2166136261u,.ok=true};
    SavedSetup v={0};
    bool ok=exchange(&io,&v);
    fclose(f);
    if (!ok) {
        free(v.eulas);
        for (unsigned i=0;i<SETUP_MAX_PROFILES;i++) free(v.profiles.entries[i].jpeg);
        fprintf(stderr,"[SETUP] Ignoring invalid Setup state in %s\n",path);
        return false;
    }
    p->language_code=v.language;
    p->region_code=v.region;
    p->keyboard_layout=v.keyboard;
    p->applet_launch_flags=v.flags;
    p->color_set=v.color;
    memcpy(p->device_nickname,v.device_nickname,sizeof(v.device_nickname));
    memcpy(p->sleep_settings,v.sleep,sizeof(v.sleep));
    memcpy(p->time_location,v.location,sizeof(v.location));
    memcpy(p->initial_launch_settings,v.initial,sizeof(v.initial));
    free(p->eula_versions);
    p->eula_versions=v.eulas;
    p->eula_version_count=v.eula_count;
    for (unsigned i=0;i<p->setup_profiles.count;i++) free(p->setup_profiles.entries[i].jpeg);
    p->setup_profiles=v.profiles;
    return true;
}

static bool create_parents(char *path) {
    for (char *p=path+1; *p; p++) if (*p=='/') {
        *p=0;
        int rc=mkdir(path,0700);
        *p='/';
        if (rc && errno!=EEXIST) return false;
    }
    return true;
}

bool setup_state_save(const char *path,const LoaderProbe *p) {
    if (!path || !*path || !setup_state_is_complete(p)) return false;
    size_t size=strlen(path)+sizeof(".XXXXXX");
    char *tmp=malloc(size);
    if (!tmp) return false;
    snprintf(tmp,size,"%s.XXXXXX",path);
    int fd=create_parents(tmp) ? mkstemp(tmp) : -1;
    if (fd<0) { free(tmp); return false; }
    FILE *f=fdopen(fd,"wb");
    bool ok=false;
    if (f) {
        SavedSetup v={.language=p->language_code,.region=p->region_code,.keyboard=p->keyboard_layout,
            .flags=p->applet_launch_flags,.color=p->color_set,.eula_count=p->eula_version_count,
            .eulas=p->eula_versions,.profiles=p->setup_profiles};
        memcpy(v.device_nickname,p->device_nickname,sizeof(v.device_nickname));
        memcpy(v.sleep,p->sleep_settings,sizeof(v.sleep));
        memcpy(v.location,p->time_location,sizeof(v.location));
        memcpy(v.initial,p->initial_launch_settings,sizeof(v.initial));
        StateIO io={.file=f,.checksum=2166136261u,.writing=true,.ok=true};
        ok=exchange(&io,&v) && fflush(f)==0 && fsync(fd)==0;
        if (fclose(f)!=0) ok=false;
        if (ok) ok=rename(tmp,path)==0;
    } else close(fd);
    if (!ok) unlink(tmp);
    free(tmp);
    return ok;
}
