#include "phone_power.h"
#include "power_route.h"
#include "vault.h"
#include "admin.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdatomic.h>
#include <string.h>
#include <stdlib.h>

// Rust projects enabled, direct Zigbee routes with explicit HomeKit visibility.
// The owner additionally authorizes exactly one such device for one leaf.
extern int32_t lh_hap_devices(uint64_t revision,lh_power_device_t *out,size_t cap);
typedef struct {
    uint8_t version, principal[32], revision[8];
    char id[41];
    uint8_t ieee[8], endpoint, profile, slot;
} record_t;
_Static_assert(sizeof(record_t)==93,"grant wire");
static atomic_flag changing=ATOMIC_FLAG_INIT;
static bool blocked;

static bool resolve(uint64_t revision,const char *id,lh_power_device_t *out)
{
    if (!lh_power_id(id) || lh_admin_pending() || !lh_admin_live_revision(revision)) return false;
    lh_power_device_t *devices=calloc(16,sizeof *devices);
    if (!devices) return false;
    int count=lh_hap_devices(revision,devices,16), matches=0;
    for (int i=0;count<=16 && i<count;i++) {
        if (!strncmp(id,devices[i].name,sizeof devices[i].name)) {
            *out=devices[i];
            matches++;
        }
    }
    free(devices);
    return matches==1 && out->profile>=1 && out->profile<=4 && out->slot<16 &&
        out->aid>=2 && out->endpoint && out->endpoint<=240 &&
        memcmp(out->ieee,(uint8_t[8]){0},8) && lh_admin_live_slot(revision,out->slot);
}

static record_t build_record(const uint8_t principal[32],uint64_t revision,const lh_power_device_t *d)
{
    record_t r={.version=1,.endpoint=d->endpoint,.profile=d->profile,.slot=d->slot};
    memcpy(r.principal,principal,32);
    memcpy(r.ieee,d->ieee,8);
    memcpy(r.id,d->name,strlen(d->name)+1);
    for (int i=7;i>=0;i--,revision>>=8) r.revision[i]=(uint8_t)revision;
    return r;
}

bool lh_power_authorize(uint64_t revision,const uint8_t principal[32],const char *id)
{
    if (!principal || !memcmp(principal,(uint8_t[32]){0},32) ||
        atomic_flag_test_and_set(&changing)) return false;
    lh_power_device_t d;
    record_t saved;
    bool ok=false;
    if (!blocked && resolve(revision,id,&d)) {
        record_t r=build_record(principal,revision,&d);
        int n=lh_power_grant_load((uint8_t*)&saved,sizeof saved);
        if (!n && lh_admin_live_slot(revision,d.slot) && !lh_admin_pending()) {
            blocked=true;
            if (lh_power_grant_save((const uint8_t*)&r,sizeof r))
                n=lh_power_grant_load((uint8_t*)&saved,sizeof saved);
        }
        // Never replace a different grant. Owner must explicitly revoke it.
        ok=n==sizeof r && !memcmp(&saved,&r,sizeof r);
        if (ok) blocked=false;
    }
    atomic_flag_clear(&changing);
    return ok;
}

bool lh_power_revoke(void)
{
    if (atomic_flag_test_and_set(&changing)) return false;
    blocked=true;
    bool ok=lh_power_grant_revoke();
    if (ok) blocked=false;
    atomic_flag_clear(&changing);
    return ok;
}

static bool lookup(uint64_t revision,const uint8_t peer[32],lh_power_device_t *device)
{
    record_t saved;
    if (blocked || !peer || !memcmp(peer,(uint8_t[32]){0},32) ||
        lh_power_grant_load((uint8_t*)&saved,sizeof saved)!=sizeof saved ||
        memcmp(saved.principal,peer,32) || saved.id[40] ||
        !resolve(revision,saved.id,device)) return false;
    record_t expected=build_record(peer,revision,device);
    return !memcmp(&saved,&expected,sizeof saved);
}

bool lh_power_scope(uint64_t revision,const uint8_t principal[32],char target[41])
{
    target[0]=0;
    if (atomic_flag_test_and_set(&changing)) return false;
    lh_power_device_t device;
    bool ok=lookup(revision,principal,&device);
    if (ok) memcpy(target,device.name,41);
    atomic_flag_clear(&changing);
    return ok;
}

enum lh_power_result lh_power_execute(uint64_t revision,const uint8_t peer[32],
    const char *body,size_t length,char receipt[144])
{
    // One canonical ASCII frame. No toggle, duplicate fields or client-supplied route.
    receipt[0]=0;
    if (!body || length<5 || length>63 || memchr(body,0,length) ||
        body[length-2]!='/' || (body[length-1]!='0' && body[length-1]!='1')) return LH_POWER_INVALID;
    const char *sep=memchr(body,'/',length-2);
    if (!sep || sep-body>40) return LH_POWER_INVALID;
    char target[41]={0}, rev[21];
    memcpy(target,body,sep-body);
    size_t digits=length-(size_t)(sep-body)-3;
    int on=body[length-1]-'0';
    if (!lh_power_id(target) || !digits || digits>20 ||
        snprintf(rev,sizeof rev,"%" PRIu64,revision)!=(int)digits ||
        memcmp(sep+1,rev,digits)) return LH_POWER_INVALID;
    if (atomic_flag_test_and_set(&changing)) return LH_POWER_UNAVAILABLE;
    lh_power_route_t route={.enabled=true};
    enum lh_power_result result=LH_POWER_DENIED;
    if (lookup(revision,peer,&route.device) && !strcmp(target,route.device.name)) {
        lh_power_grant_t scope={.revision=revision,.target=route.device.name,.allow_power=true};
        memcpy(scope.principal,peer,32);
        result=LH_POWER_UNAVAILABLE;
        if (!lh_admin_pending() && lh_route_power(peer,&scope,revision,&route,1,target,rev,on)) {
            snprintf(receipt,144,"{\"accepted\":true,\"id\":\"%s\",\"revision\":\"%s\",\"on\":%s}",
                target,rev,on?"true":"false");
            result=LH_POWER_ACCEPTED;
        }
    }
    atomic_flag_clear(&changing);
    return result;
}
