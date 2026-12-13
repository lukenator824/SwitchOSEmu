#include "setup_state.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr,"line %d: %s\n",__LINE__,#x); return 1; } } while (0)

int main(void) {
    char dir[]="/tmp/switchos-state-test.XXXXXX";
    CHECK(mkdtemp(dir));
    char path[256];
    snprintf(path,sizeof(path),"%s/setup.bin",dir);
    CHECK(!setenv("SWITCHOS_SETUP_STATE",path,1));
    char *resolved=setup_state_path();
    CHECK(resolved && !strcmp(resolved,path));
    free(resolved);
    LoaderProbe *src=calloc(1,sizeof(*src)),*dst=calloc(1,sizeof(*dst));
    CHECK(src && dst && !setup_state_load(path,dst));
    u8 message[0x800]={'S','A','M','S',1,0,0,0,28};
    CHECK(setup_state_end_message(message,sizeof(message)));
    CHECK(!setup_state_end_message(message,12));
    message[8]=8; CHECK(!setup_state_end_message(message,sizeof(message)));
    src->program.title_id=STARTER_TITLE_ID;
    src->initial_launch_settings[0]=0x35;
    CHECK(!setup_state_save(path,src) && access(path,F_OK)!=0);
    src->setup_end_requested=true;
    src->language_code=0x53552d6e65ULL;
    src->region_code=1;
    memcpy(src->device_nickname,"Local Switch",sizeof("Local Switch"));
    src->applet_launch_flags=0x23;
    strcpy(src->time_location,"America/New_York");
    u8 eula[48]={7,1,2,3},jpeg[]={0xff,0xd8,0xff,0xd9};
    src->eula_versions=eula; src->eula_version_count=1;
    SetupProfile *user=&src->setup_profiles.entries[0];
    src->setup_profiles.count=1; user->uid[0]=2; user->jpeg=jpeg; user->jpeg_size=sizeof(jpeg);
    strcpy(user->nickname,"Local"); user->edited_at=123; user->avatar=2;
    CHECK(setup_state_save(path,src) && setup_state_load(path,dst));
    CHECK(dst->language_code==src->language_code && dst->initial_launch_settings[0]==0x35 &&
          dst->applet_launch_flags==0x23 && !strcmp(dst->time_location,"America/New_York"));
    CHECK(!memcmp(dst->device_nickname,src->device_nickname,sizeof(src->device_nickname)));
    CHECK(dst->eula_version_count==1 && !memcmp(dst->eula_versions,eula,sizeof(eula)));
    CHECK(dst->setup_profiles.count==1 && !strcmp(dst->setup_profiles.entries[0].nickname,"Local") &&
          dst->setup_profiles.entries[0].avatar==2 && dst->setup_profiles.entries[0].jpeg_size==sizeof(jpeg) &&
          !memcmp(dst->setup_profiles.entries[0].jpeg,jpeg,sizeof(jpeg)));
    src->eula_version_count=UINT32_MAX;
    CHECK(!setup_state_save(path,src) && setup_state_load(path,dst));
    dst->region_code=4;
    FILE *file=fopen(path,"r+b"); CHECK(file);
    CHECK(fseek(file,20,SEEK_SET)==0 && fputc(0xa5,file)!=EOF && !fclose(file));
    CHECK(!setup_state_load(path,dst) && dst->region_code==4);
    CHECK(!truncate(path,12) && !setup_state_load(path,dst));
    free(dst->eula_versions); free(dst->setup_profiles.entries[0].jpeg);
    free(src); free(dst);
    CHECK(!unlink(path) && !rmdir(dir));
    return 0;
}
