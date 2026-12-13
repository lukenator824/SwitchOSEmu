#ifndef SWITCHOS_SETUP_PROFILE_H
#define SWITCHOS_SETUP_PROFILE_H

#include "types.h"

enum { SETUP_MAX_PROFILES = 8 };
typedef struct {
    u8 uid[16];
    u64 edited_at;
    char nickname[32];
    unsigned avatar;
    u8 *jpeg;
    size_t jpeg_size;
} SetupProfile;

typedef struct {
    SetupProfile entries[SETUP_MAX_PROFILES];
    unsigned count;
} SetupProfiles;

typedef struct {
    const char *name;
    const u8 *jpeg;
    size_t size;
} SetupProfileIcon;
extern const SetupProfileIcon setup_icons[3];

bool setup_profile_create(SetupProfiles *profiles, u8 uid_out[16]);
bool setup_profile_add(SetupProfiles *profiles, const char *name, unsigned avatar,
                       const u8 *jpeg, size_t jpeg_size, u8 uid_out[16]);
int setup_profile_find(const SetupProfiles *profiles, const u8 uid[16]);
void setup_profiles_free(SetupProfiles *profiles);

#endif
