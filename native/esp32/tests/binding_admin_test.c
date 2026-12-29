// Exercise the actual maintenance handler and Rust policy, replacing only
// platform state and the physical Zigbee transport with synthetic fixtures.
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <stdlib.h>
#include "binding_admin.h"

void *lh_alloc(size_t size,size_t align){
    void *result=NULL;
    if(align<sizeof(void*))align=sizeof(void*);
    return posix_memalign(&result,align,size)==0?result:NULL;
}
void lh_free(void *ptr){free(ptr);}
_Noreturn void lh_abort(void){abort();}
_Noreturn void rust_eh_personality(void){abort();}

static const char topology[] =
    "{\"lamps\":[{\"id\":\"desk\",\"peer\":{\"type\":\"zigbee\",\"ieee\":\"1234567890abcdef\"},"
    "\"endpoint\":3,\"profile\":\"white\"}],\"wheels\":[]}";
static uint8_t wire[40] = {
    1,1,1,1,1,1,1,1, 2,2,2,2,2,2,2,2, 3,3,3,3,3,3,3,3, 1,
    0x12,0x34,0x56,0x78,0x90,0xab,0xcd,0xef, 3, 0,0, 0,6, 3,1
};
static uint64_t saved=41;
static int64_t now,probe_delay;
static bool locked,busy,pending,offline,planned,ambiguous,changed,lost;
static unsigned writes,probes;
static uint8_t observed=3;
static uint16_t expected_cluster=6,expected_group;
static char reply[320];

int64_t esp_timer_get_time(void){return now;}
bool lh_admin_pending(void){return pending;}
bool lh_wifi_ready(void){return !offline;}
bool lh_config_inventory_ready(void){assert(locked);return !planned;}
bool lh_matter_maintenance_begin(void){
    assert(!locked);
    if(busy)return false;
    locked=true;
    return true;
}
void lh_matter_maintenance_end(void){assert(locked);locked=false;}
int lh_config_load(uint8_t *out,size_t cap,uint64_t *revision){
    assert(locked && cap>=sizeof(topology));
    *revision=saved;
    memcpy(out,topology,sizeof(topology));
    return sizeof(topology)-1;
}
bool lh_zigbee_inventory_preflight(lh_zigbee_probe_t *p){
    assert(locked);
    strcpy(p->coordinator,"0101010101010101");
    strcpy(p->pan,"0202020202020202");
    return !ambiguous;
}
bool lh_zigbee_source_probe(uint64_t revision,lh_zigbee_probe_t *p){
    assert(locked && revision==saved);
    probes++;
    now+=probe_delay;
    if(!lh_zigbee_inventory_preflight(p))return false;
    strcpy(p->ieee,changed?"0404040404040404":"0303030303030303");
    p->endpoint=1;
    p->profile=observed;
    return true;
}
bool lh_zigbee_bind_step(uint64_t rev,const lh_zigbee_probe_t *source,
                         const uint8_t target[8],uint8_t ep,uint16_t group,uint16_t cluster,int64_t plan_until_us){
    const uint8_t sdk_ieee[]={0xef,0xcd,0xab,0x90,0x78,0x56,0x34,0x12};
    assert(locked && rev==saved && source->endpoint==1 && source->profile==observed);
    assert(!strcmp(source->ieee,"0303030303030303"));
    assert(!memcmp(target,sdk_ieee,8) && ep==3);
    assert(group==expected_group && cluster==expected_cluster);
    assert(now<plan_until_us);
    writes++;
    return !lost;
}
static bool request(uint8_t op){
    uint8_t scratch[LH_CONFIG_MAX];
    const char *digest="aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    reply[0]=0;
    bool ok=binding_request(op,41,wire,digest,scratch,reply);
    assert(!locked);
    if(ok){
        assert(strstr(reply,"\"revision\":\"41\""));
        if(op==26 || op==27){
            assert(strstr(reply,digest));
            assert(strstr(reply,op==26?"\"acknowledged\":false":"\"acknowledged\":true"));
        }
    }
    return ok;
}
int main(void){
    assert(request(28) && strstr(reply,"\"bindingVersion\":1") && probes==0);
    assert(request(25) && strstr(reply,"\"mask\":3") && probes==1);
    assert(!request(27));
    bool *guards[]={&pending,&offline,&busy,&planned,&ambiguous};
    for(size_t i=0;i<sizeof(guards)/sizeof(*guards);i++){
        *guards[i]=true;
        assert(!request(26) && !request(28));
        *guards[i]=false;
    }
    // A changed identity, endpoint or target must fail even at plan time.
    const unsigned fields[]={0,8,16,24,25,33};
    for(size_t i=0;i<sizeof(fields)/sizeof(*fields);i++){
        wire[fields[i]]^=2;
        assert(!request(26));
        wire[fields[i]]^=2;
    }
    observed=1;
    assert(!request(26));
    observed=3;
    assert(request(26));
    now+=120000000;
    assert(!request(27));
    assert(request(26));
    // Valid on entry, expired exactly when the sleeping sender responds.
    now+=119000000;
    probe_delay=1000000;
    assert(!request(27) && writes==0);
    probe_delay=0;
    assert(!request(27));
    assert(request(26));
    saved++;
    assert(!request(27));
    saved--;
    assert(!request(27));
    assert(request(26));
    wire[37]=8; // Another valid command still needs its own plan.
    assert(!request(27));
    wire[37]=6;
    assert(!request(27));
    assert(request(26));
    changed=true;
    assert(!request(27));
    changed=false;
    assert(request(26));
    observed=1;
    assert(!request(27));
    observed=3;
    assert(request(26) && writes==0);
    assert(request(27) && writes==1);
    assert(!request(27) && writes==1);
    // Loss of an acknowledgement consumes the plan. No automatic replay.
    lost=true;
    assert(request(26) && !request(27) && writes==2);
    lost=false;
    assert(!request(27) && writes==2);

    // Fixed motion group joins use ZCL Add Group, not a ZDO group bind.
    wire[34]=0x12;wire[35]=0x34;
    wire[38]=1;wire[39]=2;
    observed=1;
    assert(request(26)==!!LH_ZIGBEE_GROUP_BIND);
    wire[37]=4;
    expected_cluster=4;
    expected_group=0x1234;
    assert(request(26) && writes==2);
    assert(request(27) && writes==3);
    assert(!request(27) && writes==3);
    puts("Binding administration and Rust validation passed");
    return 0;
}
