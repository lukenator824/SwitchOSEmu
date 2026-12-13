#ifndef SWITCHOS_SETUP_TIMEZONE_H
#define SWITCHOS_SETUP_TIMEZONE_H

#include "types.h"
#include <stdio.h>

typedef struct SetupTimeZones SetupTimeZones;

typedef struct {
    s32 offset;
    u8 dst, pad[3];
    s32 abbreviation;
    u8 standard, utc, reserved[2];
} ZoneType;

typedef struct {
    s32 transition_count, type_count, char_count;
    u8 go_back, go_ahead, padding[2];
    s64 times[1000];
    u8 types[1000];
    ZoneType info[128];
    char names[512];
    s32 default_type;
    u8 reserved[0x12c4];
} SetupZoneRule;

typedef struct {
    u16 year;
    u8 month, day, hour, minute, second, padding;
    s32 weekday, yearday;
    char abbreviation[8];
    u32 dst;
    s32 offset;
} SetupCalendar;

SetupTimeZones *setup_zones_open(FILE *romfs, size_t size);
void setup_zones_close(SetupTimeZones *zones);
size_t setup_zones_count(const SetupTimeZones *zones);
const char *setup_zone_name(const SetupTimeZones *zones, size_t i);
bool setup_zone_rule(const SetupTimeZones *zones, const char *name, SetupZoneRule *rule);
bool setup_zone_parse(const u8 *tzif, size_t length, SetupZoneRule *rule);
bool setup_zone_calendar(const SetupZoneRule *rule, s64 timestamp, SetupCalendar *out);
unsigned setup_zone_posix(const SetupZoneRule *rule, const SetupCalendar *local, s64 out[2]);

#endif
