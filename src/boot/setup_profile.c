#include "setup_profile.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "setup_profile_icons.h"

const SetupProfileIcon setup_icons[] = {
    {"Star", setup_star, sizeof(setup_star)},
    {"Heart", setup_heart, sizeof(setup_heart)},
    {"Sun", setup_sun, sizeof(setup_sun)}
};

int setup_profile_find(const SetupProfiles *profiles, const u8 uid[16]) {
    for (unsigned i = 0; i < profiles->count; i++)
        if (!memcmp(profiles->entries[i].uid, uid, 16)) return (int)i;
    return -1;
}

bool setup_profile_add(SetupProfiles *profiles, const char *name, unsigned avatar,
                       const u8 *jpeg, size_t jpeg_size, u8 uid_out[16]) {
    if (profiles->count >= SETUP_MAX_PROFILES || !name || !*name ||
        strlen(name) >= sizeof(profiles->entries[0].nickname) || !jpeg || !jpeg_size)
        return false;

    FILE *rng = fopen("/dev/urandom", "rb");
    if (!rng) return false;
    u8 uid[16];
    bool ok = fread(uid, 1, sizeof(uid), rng) == sizeof(uid);
    fclose(rng);
    if (!ok || !memcmp(uid, (u8[16]){0}, 16) || setup_profile_find(profiles, uid) >= 0)
        return false;
    u8 *image = malloc(jpeg_size);
    if (!image) return false;
    memcpy(image, jpeg, jpeg_size);

    SetupProfile *entry = &profiles->entries[profiles->count++];
    memcpy(entry->uid, uid, 16);
    memcpy(entry->nickname, name, strlen(name)+1);
    entry->edited_at = (u64)time(NULL);
    entry->avatar = avatar;
    entry->jpeg = image;
    entry->jpeg_size = jpeg_size;
    memcpy(uid_out, uid, 16);
    return true;
}

void setup_profiles_free(SetupProfiles *profiles) {
    for (unsigned i = 0; i < profiles->count; i++) free(profiles->entries[i].jpeg);
    memset(profiles, 0, sizeof(*profiles));
}
