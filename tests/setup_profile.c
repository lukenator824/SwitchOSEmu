#include "setup_profile.h"
#include <stdio.h>
#include <string.h>

int main(void) {
    SetupProfiles profiles = {0};
    u8 uid[16];
    const SetupProfileIcon *icon = &setup_icons[1];
    if (setup_profile_add(&profiles, "", 1, icon->jpeg, icon->size, uid)) return 1;
    for (unsigned i = 0; i < SETUP_MAX_PROFILES; i++) {
        char name[32];
        snprintf(name, sizeof(name), "Local %u", i+1);
        if (!setup_profile_add(&profiles, name, 1, icon->jpeg, icon->size, uid)) return 1;
        const SetupProfile *p = &profiles.entries[i];
        if (setup_profile_find(&profiles, uid) != (int)i || strcmp(name,p->nickname) ||
            !p->edited_at || p->avatar != 1 || p->jpeg_size != icon->size ||
            p->jpeg == icon->jpeg || memcmp(p->jpeg,icon->jpeg,icon->size)) return 1;
    }
    if (setup_profile_add(&profiles,"Extra",1,icon->jpeg,icon->size,uid) ||
        setup_profile_find(&profiles,(const u8[16]){0}) >= 0) return 1;
    setup_profiles_free(&profiles);
    return profiles.count != 0;
}
