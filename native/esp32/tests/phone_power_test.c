// From native/esp32:
// cc -std=c11 -Wall -Wextra -Werror tests/phone_power_test.c main/phone_power.c main/power_route.c -o /tmp/phone-power-test
// Host-only boundaries. The production grant and routing code are linked unchanged.
#ifdef ESP_PLATFORM
#error "Host test only"
#endif
#include "../main/admin.h"
#include "../main/phone_power.h"
#include "../main/power_route.h"
#include "../main/vault.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static const uint8_t owner[32]={1}, other[32]={2}, empty[32]={0};
static uint8_t stored[128];
static size_t stored_len;
static unsigned saves, writes;
static bool unreadable, fail_save, fail_revoke, fail_readback;
static bool pending, offline, stop_during_lookup;
static uint64_t active=8;
static int projected=2;
static lh_power_device_t devices[]={
    {.name="desk",.aid=2,.slot=0,.endpoint=1,.profile=4,.ieee={1}},
    {.name="plug",.aid=3,.slot=1,.endpoint=2,.profile=3,.ieee={2}}
};
static uint8_t dispatch_result=1;
static int last_on, last_slot;

int lh_power_grant_load(uint8_t *out,size_t cap)
{
    if(unreadable || stored_len>cap)return -1;
    memcpy(out,stored,stored_len);
    return (int)stored_len;
}

bool lh_power_grant_save(const uint8_t *data,size_t len)
{
    ++saves;
    assert(data && len && len<=sizeof stored && !stored_len);
    if(fail_save)return false;
    memcpy(stored,data,len);
    stored_len=len;
    if(fail_readback)unreadable=true;
    return true;
}

bool lh_power_grant_revoke(void)
{
    if(fail_revoke)return false;
    stored_len=0;
    memset(stored,0,sizeof stored);
    return true;
}

bool lh_admin_pending(void){return pending;}
bool lh_admin_live_revision(uint64_t revision){return active && revision==active;}
bool lh_admin_live_slot(uint64_t revision,unsigned slot)
{
    bool live=!offline && slot<2 && lh_admin_live_revision(revision);
    if(stop_during_lookup)offline=true;
    return live;
}

int32_t lh_hap_devices(uint64_t revision,lh_power_device_t *out,size_t cap)
{
    assert(revision==active && cap>=2);
    memcpy(out,devices,sizeof devices);
    return projected;
}

uint8_t lh_hap_write(const lh_power_device_t *device,int16_t on,int16_t percent)
{
    assert(device->slot<2 && !offline && !pending && (on==0 || on==1) && percent==-1);
    assert(!memcmp(device,&devices[device->slot],sizeof *device));
    ++writes;
    last_slot=device->slot;
    last_on=on;
    return dispatch_result;
}

static void denied(const uint8_t *peer)
{
    char scope[41]="stale",receipt[144]="stale";
    unsigned before=writes;
    assert(!lh_power_scope(8,peer,scope) && !scope[0]);
    assert(lh_power_execute(8,peer,"desk/8/1",8,receipt)==LH_POWER_DENIED);
    assert(!receipt[0] && writes==before);
}

static void grant_lifecycle(void)
{
    char scope[41];
    denied(owner);
    assert(!lh_power_authorize(8,NULL,"desk") && !lh_power_authorize(8,empty,"desk"));
    assert(!lh_power_authorize(8,owner,"unknown") && !lh_power_authorize(9,owner,"desk"));
    assert(saves==0);
    fail_save=true;
    assert(!lh_power_authorize(8,owner,"desk"));
    fail_save=false;
    denied(owner);
    assert(lh_power_revoke());
    fail_readback=true;
    assert(!lh_power_authorize(8,owner,"desk") && stored_len);
    fail_readback=unreadable=false;
    denied(owner); // ambiguous persistence stays blocked even after storage recovers
    assert(lh_power_revoke());
    assert(lh_power_authorize(8,owner,"desk"));
    unsigned before=saves;
    assert(lh_power_authorize(8,owner,"desk") && saves==before);
    assert(!lh_power_authorize(8,owner,"plug") && !lh_power_authorize(8,other,"desk"));
    assert(lh_power_scope(8,owner,scope) && !strcmp(scope,"desk") && saves==before);
    fail_revoke=true;
    assert(!lh_power_revoke() && stored_len);
    fail_revoke=false;
    denied(owner);
    assert(!lh_power_authorize(8,owner,"desk"));
    assert(lh_power_revoke() && !stored_len);
    denied(owner);
    assert(lh_power_authorize(8,owner,"desk"));
}

static void stale_grants(void)
{
    // Expired/unverified TLS sessions must withhold the digest. Time and
    // certificate checks belong to the transport, outside these two units.
    denied(NULL);
    denied(empty);
    denied(other);
    unreadable=true; // unavailable, revoked or replaced phone profile
    denied(owner);
    assert(!lh_power_authorize(8,owner,"desk"));
    unreadable=false;
    --stored_len;
    denied(owner);
    ++stored_len;
    // Every byte in the serialized authorization is checked against the
    // current principal, revision, canonical ID and physical route.
    for(size_t i=0;i<stored_len;i++){
        stored[i]^=1;
        denied(owner);
        stored[i]^=1;
    }
    active=9;
    denied(owner);
    char receipt[144];
    assert(lh_power_execute(9,owner,"desk/9/1",8,receipt)==LH_POWER_DENIED);
    active=8;
    pending=true;
    denied(owner);
    pending=false;
    offline=true;
    denied(owner);
    offline=false;
    projected=-1;
    denied(owner);
    projected=0; // disabled or no longer projected
    denied(owner);
    projected=17;
    denied(owner);
    projected=2;
    strcpy(devices[1].name,"desk");
    denied(owner);
    strcpy(devices[1].name,"plug");
    lh_power_device_t original=devices[0];
    devices[0].profile=3;
    denied(owner);
    devices[0]=original;
    devices[0].endpoint++;
    denied(owner);
    devices[0]=original;
    devices[0].ieee[7]++;
    denied(owner);
    devices[0]=original;
    devices[0].slot=1;
    denied(owner);
    devices[0]=original;
    assert(lh_power_execute(8,owner,"plug/8/1",8,receipt)==LH_POWER_DENIED);
    assert(!receipt[0] && !writes);
}

static void frames(void)
{
    const char *invalid[]={
        "", "a", "desk", "desk/8", "desk/8/", "/8/1", "desk//1", "desk/8/2",
        "desk/8/-1", "desk/8/true", "desk/8/toggle", "desk/8/01", "desk/8/1\n",
        "desk/8/1/0", "desk/8/1 desk/8/0", "desk/08/1", "desk/7/1", "desk/+8/1",
        "DESK/8/1", "desk /8/1", "desk_1/8/1", "desk/184467440737095516160/1",
        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa/8/1"
    };
    char receipt[144]="stale";
    for(size_t i=0;i<sizeof invalid/sizeof *invalid;i++){
        assert(lh_power_execute(8,owner,invalid[i],strlen(invalid[i]),receipt)==LH_POWER_INVALID);
        assert(!receipt[0]);
    }
    const char oversized[64]={0};
    assert(lh_power_execute(8,owner,NULL,8,receipt)==LH_POWER_INVALID);
    assert(lh_power_execute(8,owner,oversized,sizeof oversized,receipt)==LH_POWER_INVALID);
    assert(lh_power_execute(8,owner,"desk/8/1\0x",10,receipt)==LH_POWER_INVALID);
    assert(!writes);
}

static void commands(void)
{
    char receipt[144]="stale";
    stop_during_lookup=true;
    assert(lh_power_execute(8,owner,"desk/8/1",8,receipt)==LH_POWER_UNAVAILABLE);
    assert(!writes && !receipt[0]);
    stop_during_lookup=offline=false;
    for(int i=0;i<2;i++){
        dispatch_result=i?2:0; // offline, then busy with a wheel event
        assert(lh_power_execute(8,owner,"desk/8/0",8,receipt)==LH_POWER_UNAVAILABLE);
        assert(!receipt[0] && writes==(unsigned)i+1);
    }
    dispatch_result=1;
    for(int i=0;i<2;i++){
        assert(lh_power_execute(8,owner,"desk/8/1",8,receipt)==LH_POWER_ACCEPTED);
        assert(!strcmp(receipt,"{\"accepted\":true,\"id\":\"desk\",\"revision\":\"8\",\"on\":true}"));
        assert(writes==(unsigned)i+3 && last_on==1 && last_slot==0);
    }
    assert(lh_power_revoke() && lh_power_authorize(8,other,"plug"));
    denied(owner);
    assert(lh_power_execute(8,other,"plug/8/0",8,receipt)==LH_POWER_ACCEPTED);
    assert(!strcmp(receipt,"{\"accepted\":true,\"id\":\"plug\",\"revision\":\"8\",\"on\":false}"));
    assert(writes==5 && last_on==0 && last_slot==1);
    assert(lh_power_revoke());
    active=UINT64_MAX-1;
    strcpy(devices[0].name,"abcdefghijabcdefghijabcdefghijabcdefghij");
    assert(lh_power_authorize(active,owner,devices[0].name));
    const char longest[]="abcdefghijabcdefghijabcdefghijabcdefghij/18446744073709551614/0";
    assert(sizeof longest-1==63);
    assert(lh_power_execute(active,owner,longest,sizeof longest-1,receipt)==LH_POWER_ACCEPTED);
    assert(writes==6 && last_on==0 && last_slot==0);
}

int main(void)
{
    grant_lifecycle();
    stale_grants();
    frames();
    commands();
    puts("Phone power grant, scoped dispatch and canonical frame checks passed");
}
