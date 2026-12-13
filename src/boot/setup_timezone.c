#include "setup_timezone.h"
#include "romfs_reader.h"
#include <ctype.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

_Static_assert(sizeof(SetupZoneRule) == 0x4000, "Horizon time-zone rule ABI");
_Static_assert(sizeof(SetupCalendar) == 0x20, "Horizon calendar ABI");

struct SetupTimeZones { RomfsReader archive; char (*names)[36]; size_t count; };

static u64 big(const u8 *p, unsigned n) {
    u64 v = 0;
    while (n--) v = v * 256 + *p++;
    return v;
}

SetupTimeZones *setup_zones_open(FILE *romfs, size_t size) {
    SetupTimeZones *db=calloc(1,sizeof(*db));
    if (!db) return NULL;
    if (!romfs_reader_open(&db->archive,romfs,size)) goto fail;
    RomfsFile list = romfs_reader_find(&db->archive,"binaryList.txt");
    if (!list.size) goto fail;
    size_t lines=1;
    for (size_t i=0;i<list.size;i++) if (list.data[i]=='\n' || list.data[i]=='\r') lines++;
    db->names = calloc(lines,sizeof(*db->names));
    if (!db->names) goto fail;
    for (size_t i=0; i<list.size;) {
        size_t begin=i;
        while (i<list.size && list.data[i]!='\r' && list.data[i]!='\n') i++;
        size_t len=i-begin;
        if (len && len<sizeof(*db->names)) memcpy(db->names[db->count++],list.data+begin,len);
        while (i<list.size && (list.data[i]=='\r' || list.data[i]=='\n')) i++;
    }
    if (db->count) return db;
fail:
    setup_zones_close(db);
    return NULL;
}

void setup_zones_close(SetupTimeZones *db) {
    if (db) { free(db->names); romfs_reader_close(&db->archive); free(db); }
}

size_t setup_zones_count(const SetupTimeZones *db) { return db ? db->count : 1; }
const char *setup_zone_name(const SetupTimeZones *db, size_t i) {
    if (i >= setup_zones_count(db)) return NULL;
    return db ? db->names[i] : "UTC";
}

typedef struct { int month, week, day, seconds; } Change;
typedef struct { char name[16]; int offset, type; Change change; } Season;

static bool number(const char **p, int max, int *out) {
    const char *s=*p;
    if (!isdigit((unsigned char)*s)) return false;
    int value=0;
    do {
        value=value*10+(*s++-'0');
        if (value>max) return false;
    } while (isdigit((unsigned char)*s));
    *out=value;
    *p=s;
    return true;
}

static bool hours(const char **p, int *seconds) {
    int sign=(**p=='-') ? -1 : 1, h=0, m=0, s=0;
    if (**p=='-' || **p=='+') (*p)++;
    if (!number(p,167,&h)) return false;
    if (**p==':') { (*p)++; if (!number(p,59,&m)) return false; }
    if (**p==':') { (*p)++; if (!number(p,59,&s)) return false; }
    *seconds=sign*(h*3600 + m*60 + s);
    return true;
}

static bool season_name(const char **p, Season *s) {
    bool quoted=**p=='<';
    if (quoted) (*p)++;
    const char *start=*p;
    while (**p && (quoted ? **p!='>' : isalpha((unsigned char)**p))) (*p)++;
    size_t n=*p-start;
    if (!n || n>=sizeof(s->name) || (quoted && **p!='>')) return false;
    memcpy(s->name,start,n);
    if (quoted) (*p)++;
    return true;
}

static bool change_date(const char **p, Change *c) {
    if (strncmp(*p,",M",2)) return false;
    *p+=2;
    if (!number(p,12,&c->month) || !c->month || **p!='.') return false;
    (*p)++;
    if (!number(p,5,&c->week) || !c->week || **p!='.') return false;
    (*p)++;
    if (!number(p,6,&c->day)) return false;
    c->seconds=7200;
    if (**p=='/') { (*p)++; return hours(p,&c->seconds); }
    return true;
}

static s64 change_time(int year,const Change *c,int offset_before) {
    struct tm first = {.tm_year=year-1900,.tm_mon=c->month-1,.tm_mday=1};
    s64 start=timegm(&first);
    struct tm next = {.tm_year=year-1900,.tm_mon=c->month,.tm_mday=1};
    int days=(int)((timegm(&next)-start)/86400);
    int day=(c->day-first.tm_wday+7)%7+7*(c->week-1);
    if (day>=days) day-=7;
    return start + day*86400 + c->seconds - offset_before;
}

static bool season_type(SetupZoneRule *r,Season *s,bool dst) {
    for (int i=0; i<r->type_count; i++) {
        ZoneType *t=&r->info[i];
        if (t->offset==s->offset && t->dst==dst && !strcmp(r->names+t->abbreviation,s->name)) {
            s->type=i;
            return true;
        }
    }
    size_t n=strlen(s->name)+1;
    if (r->type_count>=128 || n>sizeof(r->names)-(size_t)r->char_count) return false;
    s->type=r->type_count++;
    r->info[s->type]=(ZoneType){.offset=s->offset,.dst=dst,.abbreviation=r->char_count};
    memcpy(r->names+r->char_count,s->name,n);
    r->char_count+=(int)n;
    return true;
}

/* The firmware uses 64-bit transition times after a single TZif header.
   Its POSIX tail describes annual DST after the last explicit transition. */
static bool extend_rule(SetupZoneRule *r,const char *tail) {
    if (!*tail) return true;
    Season std={0},dst={0};
    if (!season_name(&tail,&std) || !hours(&tail,&std.offset)) return false;
    std.offset=-std.offset;
    if (!*tail) return true;
    if (!season_name(&tail,&dst)) return false;
    if (*tail==',') dst.offset=std.offset+3600;
    else { if (!hours(&tail,&dst.offset)) return false; dst.offset=-dst.offset; }
    if (!change_date(&tail,&dst.change) || !change_date(&tail,&std.change) || *tail ||
        !season_type(r,&std,false) || !season_type(r,&dst,true)) return false;
    time_t last=r->transition_count ? r->times[r->transition_count-1] : 0;
    struct tm year;
    if (!gmtime_r(&last,&year)) return false;
    int first=year.tm_year+1900;
    for (int y=first; y<=first+401 && r->transition_count<=998; ++y) {
        s64 begin=change_time(y,&dst.change,std.offset);
        s64 end=change_time(y,&std.change,dst.offset);
        s64 times[2]={begin<end ? begin : end,begin<end ? end : begin};
        int types[2]={begin<end ? dst.type : std.type,begin<end ? std.type : dst.type};
        for (unsigned i=0; i<2; i++) if (times[i]>last) {
            r->times[r->transition_count]=times[i];
            r->types[r->transition_count++]=(u8)types[i];
        }
    }
    if (r->transition_count && r->times[r->transition_count-1]-last >= 12622780800LL) r->go_ahead=1;
    return true;
}

bool setup_zone_parse(const u8 *b, size_t size, SetupZoneRule *r) {
    if (!b || size<44 || memcmp(b,"TZif",4)) return false;
    u32 utc=(u32)big(b+20,4),standard=(u32)big(b+24,4),leaps=(u32)big(b+28,4);
    u32 n=(u32)big(b+32,4),types=(u32)big(b+36,4),chars=(u32)big(b+40,4);
    if (n>1000 || !types || types>128 || !chars || chars>512 || leaps ||
        (utc && utc!=types) || (standard && standard!=types)) return false;
    size_t end=44+9*n+6*types+chars+standard+utc;
    if (end>size) return false;
    memset(r,0,sizeof(*r));
    r->transition_count=(s32)n; r->type_count=(s32)types; r->char_count=(s32)chars;
    const u8 *p=b+44;
    for (unsigned i=0;i<n;i++,p+=8) {
        r->times[i]=(s64)big(p,8);
        if (i && r->times[i]<=r->times[i-1]) return false;
    }
    for (unsigned i=0;i<n;i++,p++) {
        if (*p>=types) return false;
        r->types[i]=*p;
    }
    for (unsigned i=0;i<types;i++,p+=6) {
        if (p[5]>=chars) return false;
        r->info[i]=(ZoneType){.offset=(s32)big(p,4),.dst=p[4],.abbreviation=p[5]};
    }
    memcpy(r->names,p,chars); p+=chars;
    if (r->names[chars-1]!=0) return false;
    for (unsigned i=0;i<standard;i++) r->info[i].standard=*p++;
    for (unsigned i=0;i<utc;i++) r->info[i].utc=*p++;
    if (n && r->info[r->types[0]].dst)
        for (unsigned i=0;i<types;i++) if (!r->info[i].dst) { r->default_type=(s32)i; break; }
    if (end==size) return true;
    if (size-end<2 || size-end>128 || *p!='\n' || b[size-1]!='\n') return false;
    char tail[128]={0};
    memcpy(tail,p+1,size-end-2);
    return extend_rule(r,tail);
}

bool setup_zone_rule(const SetupTimeZones *db, const char *name, SetupZoneRule *r) {
    if (!strcmp(name,"UTC")) {
        memset(r,0,sizeof(*r));
        r->type_count=1; r->char_count=4;
        memcpy(r->names,"UTC",4);
        return true;
    }
    if (!db || !*name || strlen(name)>=36 || strstr(name,"..")) return false;
    char path[48];
    snprintf(path,sizeof(path),"zoneinfo/%s",name);
    RomfsFile zone=romfs_reader_find(&db->archive,path);
    return setup_zone_parse(zone.data,zone.size,r);
}

bool setup_zone_calendar(const SetupZoneRule *r, s64 stamp, SetupCalendar *out) {
    if (r->transition_count<0 || r->transition_count>1000 || r->type_count<1 || r->type_count>128 ||
        r->char_count<=0 || r->char_count>512) return false;
    s64 key=stamp;
    if (r->go_ahead && r->transition_count) {
        s64 last=r->times[r->transition_count-1];
        const u64 period=12622780800ULL;
        if (stamp>last && last>INT64_MIN+(s64)period)
            key=last-(s64)((period-((u64)stamp-(u64)last)%period)%period);
    }
    int lo=0,hi=r->transition_count;
    while (lo<hi) {
        int mid=lo+(hi-lo)/2;
        if (r->times[mid]<=key) lo=mid+1; else hi=mid;
    }
    int i=lo ? r->types[lo-1] : r->default_type;
    if (i<0 || i>=r->type_count) return false;
    const ZoneType *t=&r->info[i];
    if (t->abbreviation<0 || t->abbreviation>=r->char_count) return false;
    size_t n=strnlen(r->names+t->abbreviation,r->char_count-t->abbreviation);
    if (n==(size_t)(r->char_count-t->abbreviation)) return false;
    time_t local;
    if (__builtin_add_overflow(stamp,t->offset,&local)) return false;
    struct tm tm;
    if (!gmtime_r(&local,&tm) || tm.tm_year < -1900 || tm.tm_year > 32767-1900) return false;
    *out=(SetupCalendar){.year=(u16)(tm.tm_year+1900),.month=(u8)(tm.tm_mon+1),.day=(u8)tm.tm_mday,
        .hour=(u8)tm.tm_hour,.minute=(u8)tm.tm_min,.second=(u8)tm.tm_sec,.weekday=tm.tm_wday,
        .yearday=tm.tm_yday,.dst=t->dst,.offset=t->offset};
    memcpy(out->abbreviation,r->names+t->abbreviation,n>7 ? 7 : n);
    return true;
}

unsigned setup_zone_posix(const SetupZoneRule *r,const SetupCalendar *local,s64 out[2]) {
    if (r->type_count<1 || r->type_count>128) return 0;
    struct tm tm={.tm_year=local->year-1900,.tm_mon=local->month-1,.tm_mday=local->day,
                  .tm_hour=local->hour,.tm_min=local->minute,.tm_sec=local->second};
    s64 wall=timegm(&tm);
    unsigned n=0;
    for (int i=0;i<r->type_count && n<2;i++) {
        s64 posix=wall-r->info[i].offset;
        SetupCalendar check;
        if (setup_zone_calendar(r,posix,&check) && !memcmp(local,&check,7) &&
            (!n || out[0]!=posix)) out[n++]=posix;
    }
    if (n==2 && out[1]<out[0]) { s64 tmp=out[1]; out[1]=out[0]; out[0]=tmp; }
    return n;
}
