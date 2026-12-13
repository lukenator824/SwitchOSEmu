#include "setup_timezone.h"
#include <stdio.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr,"line %d: %s\n",__LINE__,#expr); return 1; } } while (0)

int main(void) {
    /* Equivalent to a slim 64-bit TZif with US POSIX continuation rules. */
    u8 file[128]={0};
    memcpy(file,"TZif2",5);
    file[39]=2; file[43]=8;
    const u8 types[]={0xff,0xff,0xb9,0xb0,0,0, 0xff,0xff,0xc7,0xc0,1,4};
    memcpy(file+44,types,sizeof(types));
    memcpy(file+56,"EST\0EDT",8);
    const char tail[]="\nEST5EDT,M3.2.0,M11.1.0\n";
    memcpy(file+64,tail,sizeof(tail)-1);
    size_t size=64+sizeof(tail)-1;
    SetupZoneRule rule;
    CHECK(setup_zone_parse(file,size,&rule));
    SetupCalendar cal;
    CHECK(setup_zone_calendar(&rule,1710053999,&cal));
    CHECK(cal.hour==1 && cal.minute==59 && cal.offset==-18000 && !cal.dst);
    CHECK(setup_zone_calendar(&rule,1710054000,&cal));
    CHECK(cal.hour==3 && cal.minute==0 && cal.offset==-14400 && cal.dst && !strcmp(cal.abbreviation,"EDT"));
    s64 times[2];
    CHECK(setup_zone_posix(&rule,&cal,times)==1 && times[0]==1710054000);
    cal.hour=2;
    CHECK(!setup_zone_posix(&rule,&cal,times));
    CHECK(setup_zone_calendar(&rule,1730611800,&cal));
    CHECK(setup_zone_posix(&rule,&cal,times)==2 && times[0]==1730611800 && times[1]==1730615400);
    CHECK(!setup_zone_parse(file,size-3,&rule));
    CHECK(setup_zone_rule(NULL,"UTC",&rule));
    CHECK(setup_zone_calendar(&rule,0,&cal) && cal.year==1970 && cal.day==1 && cal.weekday==4);
    return 0;
}
