// Configuration only: no Wi-Fi secrets, Matter key, setup code or fabric data.
// Single NVS blob pairs revision and exact JSON. NVS commit is required before
// reporting success; errors never erase existing partitions.
#include "config.h"
#include "wifi.h"
#include "matter.h"
#include "vault.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <errno.h>
#include <inttypes.h>
#include "esp_console.h"
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_flash.h"

#define PART "lh_config"
#define NS "topology"
#define KEY "current"
#define HEADER 12
#define CONFIG_PLAN_TTL_US (300LL * 1000000)
static bool available;
static uint8_t *candidate;
static size_t candidate_len;
static uint64_t candidate_base;
static int64_t staged_at;
static bool remote_candidate;
static uint64_t registration_node;
static uint16_t registration_endpoint;
static uint8_t registration_profile;
static atomic_flag config_owner = ATOMIC_FLAG_INIT;

size_t lh_config_append_matter_lamp(
    const uint8_t *old, size_t old_len, uint64_t node, uint16_t endpoint,
    uint8_t profile, const uint8_t *id, size_t id_len, uint8_t *out, size_t cap);

static bool acquire_config(void) {
    return !atomic_flag_test_and_set_explicit(&config_owner, memory_order_acquire);
}

static void release_config(void) {
    atomic_flag_clear_explicit(&config_owner, memory_order_release);
}

static void put_revision(uint8_t *record,uint64_t revision) {
    memcpy(record,"LHC1",4);
    for (unsigned i=0;i<8;i++) record[4+i]=(uint8_t)(revision>>(8*i));
}
static uint64_t get_revision(const uint8_t *record) {
    uint64_t rev=0;
    for (unsigned i=0;i<8;i++) rev|=(uint64_t)record[4+i]<<(8*i);
    return rev;
}
int lh_config_load(uint8_t *out,size_t cap,uint64_t *revision) {
    if (!available || !out || !revision) return -1;
    nvs_handle_t handle;
    esp_err_t err=nvs_open_from_partition(PART,NS,NVS_READONLY,&handle);
    if (err==ESP_ERR_NVS_NOT_FOUND) {*revision=0;return 0;}
    if (err!=ESP_OK) return -1;
    size_t len=0;
    err=nvs_get_blob(handle,KEY,NULL,&len);
    if (err==ESP_ERR_NVS_NOT_FOUND) {nvs_close(handle);*revision=0;return 0;}
    if (err!=ESP_OK || len<=HEADER || len>LH_CONFIG_MAX+HEADER || len-HEADER>cap) {nvs_close(handle);return -1;}
    uint8_t *record=malloc(len);
    if (!record) {nvs_close(handle);return -1;}
    size_t read_len=len;
    err=nvs_get_blob(handle,KEY,record,&read_len);
    nvs_close(handle);
    int result=-1;
    // Reject a changed length between query and read; never parse beyond
    // the allocated buffer or treat a changing record as authoritative.
    if (err==ESP_OK && read_len==len && len>HEADER && !memcmp(record,"LHC1",4) &&
        get_revision(record)!=0 && lh_config_validate(record+HEADER,len-HEADER)) {
        *revision=get_revision(record);
        memcpy(out,record+HEADER,len-HEADER);
        result=(int)(len-HEADER);
    }
    free(record);
    return result;
}
static void discard(void) {
    // A mistakenly pasted secret in an invalid topology must not remain in
    // the staging buffer. Nothing is written before validated apply.
    if(candidate){lh_wipe(candidate,LH_CONFIG_MAX+1);free(candidate);}
    candidate=NULL;candidate_len=0;candidate_base=0;staged_at=0;
    remote_candidate=false;registration_node=0;registration_endpoint=0;registration_profile=0;
}
static int64_t plan_remaining_us(void){
    if(!candidate)return 0;
    int64_t now=esp_timer_get_time();
    if(now<staged_at||now-staged_at>=CONFIG_PLAN_TTL_US)return 0;
    return CONFIG_PLAN_TTL_US-(now-staged_at);
}
static bool plan_live(void){return plan_remaining_us()>0;}
bool lh_config_inventory_ready(void){
    if(!acquire_config())return false;
    bool ok=available && !plan_live();
    release_config();
    return ok;
}
static bool plan_digest(char out[65]){
    static const char hex[]="0123456789abcdef";
    uint8_t hash[32];
    if(!lh_plan_digest(candidate,candidate_len,hash))return false;
    for(size_t i=0;i<32;i++){out[i*2]=hex[hash[i]>>4];out[i*2+1]=hex[hash[i]&15];}
    out[64]=0;
    return true;
}
static bool parse_revision(const char *text,uint64_t *result) {
    if (!*text) return false;
    for (const char *p=text;*p;++p) if (*p<'0'||*p>'9') return false;
    errno=0;char *end;
    unsigned long long number=strtoull(text,&end,10);
    if (errno||*end) return false;
    *result=number;return true;
}
static int show(int argc,char **argv) {
    (void)argv;
    if (argc!=1) return 1;
    uint8_t *current=malloc(LH_CONFIG_MAX);
    if (!current) return 1;
    uint64_t rev=0;
    int n=lh_config_load(current,LH_CONFIG_MAX,&rev);
    if (n>=0) {
        printf("config revision=%" PRIu64 "\n",rev);
        if(n) {fwrite(current,1,n,stdout);puts("");}
    } else puts("Configuration storage unavailable or invalid; not erased.");
    free(current);return n<0;
}
static bool describe_plan(const uint8_t *current,int n,uint64_t rev){
    uint8_t lamps,wheels;
    if (!lh_config_summary(candidate,candidate_len,&lamps,&wheels)) return false;
    uint8_t effective[512];
    size_t effective_len=lh_config_effective_color(candidate,candidate_len,effective,sizeof(effective));
    char digest[65];
    if (!effective_len || !plan_digest(digest)) return false;
    candidate_base=rev;
    bool changed=(size_t)n!=candidate_len || memcmp(current,candidate,candidate_len)!=0;
    printf("config plan base=%" PRIu64 " changed=%u lamps=%u wheels=%u diff.colorProfile=%u\n",
           rev,changed,lamps,wheels,lh_config_color_changed(n?current:NULL,n,candidate,candidate_len));
    printf("effective.colorProfile=");fwrite(effective,1,effective_len,stdout);puts("");
    puts("Candidate topology to be applied:");
    fwrite(candidate,1,candidate_len,stdout);puts("");
    printf("plan.sha256=%s\n",digest);
    return true;
}

size_t lh_config_append_zigbee(const uint8_t *old,size_t n,const uint8_t *address,
    uint8_t endpoint,uint8_t profile,const uint8_t *id,size_t id_len,uint8_t *out,size_t cap);

bool lh_config_stage_zigbee(uint64_t expected,const char address[17],uint8_t endpoint,
                            uint8_t profile,const char *role){
    if(!role || !address || expected==UINT64_MAX || !acquire_config())return false;
    bool ok=false;
    uint8_t *current=NULL;
    if(!available || plan_live() || lh_matter_route_busy())goto done;
    discard();
    current=malloc(LH_CONFIG_MAX);
    if(!current)goto done;
    uint64_t revision=0;
    int n=lh_config_load(current,LH_CONFIG_MAX,&revision);
    if(n<0 || revision!=expected)goto done;
    candidate=calloc(1,LH_CONFIG_MAX+1);
    if(!candidate)goto done;
    candidate_len=lh_config_append_zigbee(current,n,(const uint8_t *)address,endpoint,profile,
        (const uint8_t *)role,strnlen(role,41),candidate,LH_CONFIG_MAX);
    if(!candidate_len || lh_config_color_changed(n?current:NULL,n,candidate,candidate_len) ||
       !describe_plan(current,n,revision)){
        discard();goto done;
    }
    staged_at=esp_timer_get_time();
    ok=true;
done:
    free(current);
    release_config();
    return ok;
}

static int plan_locked(int argc,char **argv) {
    (void)argv;
    if ((registration_node || remote_candidate) && plan_live()) return 1;
    discard();
    if (argc!=1 || !available || lh_matter_route_busy()) return 1;
    uint8_t *current=malloc(LH_CONFIG_MAX);
    candidate=calloc(1,LH_CONFIG_MAX+1);
    if (!current||!candidate) goto failed;
    uint64_t rev=0;int n=lh_config_load(current,LH_CONFIG_MAX,&rev);
    if (n<0 || !lh_hidden_input("Candidate topology JSON (single line)",(char*)candidate,LH_CONFIG_MAX+1)) goto failed;
    candidate_len=strlen((char*)candidate);
    if(!describe_plan(current,n,rev))goto failed;
    bool changed=(size_t)n!=candidate_len || memcmp(current,candidate,candidate_len)!=0;
    free(current);
    if(!changed) discard();
    else{staged_at=esp_timer_get_time();puts("Topology plan expires in 5 minutes; apply separately against the base revision.");}
    return 0;
failed:
    free(current);discard();puts("Configuration rejected; existing revision unchanged.");return 1;
}

static int plan(int argc,char **argv) {
    if (!acquire_config()) return 1;
    int result=plan_locked(argc,argv);
    release_config();
    return result;
}

// The caller owns both the config guard and the routing maintenance lease.
static lh_config_registration_result_t commit_candidate(uint64_t expected) {
    uint8_t *old=malloc(LH_CONFIG_MAX);
    if (!old) return LH_CONFIG_REGISTRATION_UNAVAILABLE;
    uint64_t actual;
    int n=lh_config_load(old,LH_CONFIG_MAX,&actual);
    free(old);
    if (n<0) return LH_CONFIG_REGISTRATION_UNAVAILABLE;
    if (actual!=expected) return LH_CONFIG_REGISTRATION_STALE_REVISION;
    if (!plan_live() || !lh_config_validate(candidate,candidate_len))
        return LH_CONFIG_REGISTRATION_STALE_PLAN;
    size_t len=HEADER+candidate_len;
    uint8_t *record=malloc(len);
    if (!record) return LH_CONFIG_REGISTRATION_UNAVAILABLE;
    put_revision(record,expected+1);
    memcpy(record+HEADER,candidate,candidate_len);
    nvs_handle_t handle;
    esp_err_t err=nvs_open_from_partition(PART,NS,NVS_READWRITE,&handle);
    if (err==ESP_OK) {
        err=nvs_set_blob(handle,KEY,record,len);
        if(err==ESP_OK) err=nvs_commit(handle);
        nvs_close(handle);
    }
    free(record);
    return err==ESP_OK ? LH_CONFIG_REGISTRATION_OK : LH_CONFIG_REGISTRATION_COMMIT_FAILED;
}

static bool matches_plan(uint64_t expected,const char *digest) {
    char actual[65];
    return available && plan_live() && expected==candidate_base && expected!=UINT64_MAX &&
        digest && plan_digest(actual) && strcmp(digest,actual)==0;
}

// No controller pause for inspection. Keep independent registrations and USB
// plans intact, including when a network client retries a lost plan response.
bool lh_remote_plan(uint64_t revision,const uint8_t *json,size_t len,char result[256]) {
    if(!result)return false;
    result[0]=0;
    if(!json || !len || len>LH_CONFIG_MAX || !revision || revision==UINT64_MAX ||
       !acquire_config())return false;
    bool ok=false,changed=false;
    uint8_t *current=NULL;
    if(!available || (plan_live() && !remote_candidate))goto done;
    discard();
    current=malloc(LH_CONFIG_MAX);
    uint64_t actual=0;
    int n=current?lh_config_load(current,LH_CONFIG_MAX,&actual):-1;
    uint8_t lamps,wheels;
    if(n<=0 || actual!=revision || !lh_config_summary(json,len,&lamps,&wheels) ||
       !lh_vault_prepare_remote(revision,json,len,false))goto done;
    candidate=calloc(1,LH_CONFIG_MAX+1);
    if(!candidate)goto done;
    memcpy(candidate,json,len);
    candidate_len=len;
    candidate_base=revision;
    remote_candidate=true;
    changed=(size_t)n!=len || memcmp(current,json,len)!=0;
    char digest[65];
    if(plan_digest(digest)){
        int written=snprintf(result,256,
            "{\"ok\":true,\"revision\":\"%" PRIu64 "\",\"changed\":%s,\"lamps\":%u,\"wheels\":%u,"
            "\"diff.colorProfile\":%s,\"digest\":\"%s\"}",
            revision,changed?"true":"false",lamps,wheels,
            lh_config_color_changed(current,n,json,len)?"true":"false",digest);
        ok=written>0 && written<256;
    }
    if(ok && changed)staged_at=esp_timer_get_time();
    else discard();
done:
    free(current);
    release_config();
    return ok;
}

bool lh_remote_apply(uint64_t revision,const char *digest) {
    if(!acquire_config())return false;
    bool ok=false;
    if(remote_candidate && matches_plan(revision,digest) && lh_matter_maintenance_begin()){
        // First seal the exact reviewed successor. A reset on either side of
        // the topology write can therefore still recover a matching boot.
        ok=lh_vault_prepare_remote(revision,candidate,candidate_len,true) &&
            commit_candidate(revision)==LH_CONFIG_REGISTRATION_OK;
        discard();
        lh_matter_maintenance_end();
    }
    release_config();
    return ok;
}

static int apply_locked(int argc,char **argv) {
    if (registration_node || remote_candidate) return 1;
    uint64_t expected;
    if (argc!=3 || !parse_revision(argv[1],&expected) || !matches_plan(expected,argv[2]) ||
        !lh_matter_maintenance_begin()) {
        discard();puts("Topology plan stale or unavailable; replan.");return 1;
    }
    lh_config_registration_result_t result=commit_candidate(expected);
    lh_matter_maintenance_end();
    discard();
    if (result==LH_CONFIG_REGISTRATION_COMMIT_FAILED) {
        puts("Commit failed; inspect stored revision.");return 1;
    }
    if (result!=LH_CONFIG_REGISTRATION_OK) {
        puts("Stale or invalid topology plan; replan.");return 1;
    }
    printf("config applied revision=%" PRIu64 "; controller remains stopped\n",expected+1);
    return 0;
}

static int apply(int argc,char **argv) {
    if (!acquire_config()) return 1;
    int result=apply_locked(argc,argv);
    release_config();
    return result;
}

static int plan_status_locked(int argc,char **argv){
    (void)argv;if(argc!=1)return 1;
    if(!candidate){puts("config_plan=none");return 0;}
    int64_t remaining=plan_remaining_us();char digest[65];
    if(!remaining||!plan_digest(digest)){discard();puts("config_plan=expired; replan");return 0;}
    printf("config_plan=staged base=%" PRIu64 " expires_in_seconds=%" PRId64 " plan.sha256=%s\n",candidate_base,(remaining+999999)/1000000,digest);
    return 0;
}

static int plan_status(int argc,char **argv) {
    if (!acquire_config()) return 1;
    int result=plan_status_locked(argc,argv);
    release_config();
    return result;
}

static int cancel(int argc,char **argv) {
    (void)argv;
    if (argc!=1 || !acquire_config()) return 1;
    discard();
    release_config();
    return 0;
}

static lh_config_registration_result_t registration_plan_locked(
    uint64_t expected, uint64_t node, uint16_t endpoint, uint8_t profile,
    const char *id, char digest[65]) {
    if (!available) return LH_CONFIG_REGISTRATION_UNAVAILABLE;
    if (lh_matter_route_busy() || (candidate && !registration_node && plan_live()))
        return LH_CONFIG_REGISTRATION_BUSY;
    if (!node || !id || !digest || expected==UINT64_MAX)
        return LH_CONFIG_REGISTRATION_INVALID;
    size_t id_len=strnlen(id,41);
    if (!id_len || id_len>40) return LH_CONFIG_REGISTRATION_INVALID;
    if (!lh_vault_peer_confirmed(node)) return LH_CONFIG_REGISTRATION_NOT_CONFIRMED;

    uint8_t *current=malloc(LH_CONFIG_MAX);
    if (!current) return LH_CONFIG_REGISTRATION_UNAVAILABLE;
    uint64_t actual;
    int n=lh_config_load(current,LH_CONFIG_MAX,&actual);
    if (n<0 || actual!=expected) {
        free(current);
        return n<0 ? LH_CONFIG_REGISTRATION_UNAVAILABLE : LH_CONFIG_REGISTRATION_STALE_REVISION;
    }

    uint8_t *next=calloc(1,LH_CONFIG_MAX+1);
    if (!next) {
        free(current);
        return LH_CONFIG_REGISTRATION_UNAVAILABLE;
    }
    size_t len=lh_config_append_matter_lamp(current,n,node,endpoint,profile,
        (const uint8_t *)id,id_len,next,LH_CONFIG_MAX);
    free(current);
    if (!len) {
        free(next);
        return LH_CONFIG_REGISTRATION_INVALID;
    }
    discard();
    candidate=next;
    candidate_len=len;
    candidate_base=expected;
    registration_node=node;
    registration_endpoint=endpoint;
    registration_profile=profile;
    staged_at=esp_timer_get_time();
    if (!plan_digest(digest)) {
        discard();
        return LH_CONFIG_REGISTRATION_UNAVAILABLE;
    }
    return LH_CONFIG_REGISTRATION_OK;
}

lh_config_registration_result_t lh_config_registration_plan(
    uint64_t expected,uint64_t node,uint16_t endpoint,uint8_t profile,const char *id,char digest[65]) {
    if (digest) digest[0]='\0';
    if (!acquire_config()) return LH_CONFIG_REGISTRATION_BUSY;
    lh_config_registration_result_t result=registration_plan_locked(expected,node,endpoint,profile,id,digest);
    release_config();
    return result;
}

static lh_config_registration_result_t registration_apply_locked(
    uint64_t expected,const char *digest,uint64_t node,uint16_t endpoint,uint8_t profile,uint64_t *new_revision) {
    if (!available) return LH_CONFIG_REGISTRATION_UNAVAILABLE;
    if (!new_revision) return LH_CONFIG_REGISTRATION_INVALID;
    if (!registration_node || registration_node!=node || registration_endpoint!=endpoint ||
        registration_profile!=profile || !matches_plan(expected,digest))
        return LH_CONFIG_REGISTRATION_STALE_PLAN;
    if (!lh_matter_maintenance_begin()) return LH_CONFIG_REGISTRATION_BUSY;
    lh_config_registration_result_t result=lh_vault_peer_confirmed(node)
        ? commit_candidate(expected) : LH_CONFIG_REGISTRATION_NOT_CONFIRMED;
    lh_matter_maintenance_end();
    discard();
    if (result==LH_CONFIG_REGISTRATION_OK) *new_revision=expected+1;
    return result;
}

lh_config_registration_result_t lh_config_registration_apply(
    uint64_t expected,const char *digest,uint64_t node,uint16_t endpoint,uint8_t profile,uint64_t *new_revision) {
    if (!acquire_config()) return LH_CONFIG_REGISTRATION_BUSY;
    lh_config_registration_result_t result=registration_apply_locked(expected,digest,node,endpoint,profile,new_revision);
    release_config();
    return result;
}

void lh_config_register_console(void) {
    available=nvs_flash_init_partition(PART)==ESP_OK;
    if (!available) puts("Topology partition unavailable; bench mode still available. No erase attempted.");
    const esp_console_cmd_t cmds[]={
        {.command="config-show",.help="Read persistent topology and revision",.func=show},
        {.command="config-plan",.help="Validate and stage candidate topology JSON",.func=plan},
        {.command="config-plan-status",.help="Inspect staged plan revision and remaining lifetime",.func=plan_status},
        {.command="config-apply",.help="Commit: config-apply EXPECTED_REVISION SHA256",.func=apply},
        {.command="config-cancel",.help="Discard staged candidate",.func=cancel}
    };
    for(unsigned i=0;i<sizeof(cmds)/sizeof(cmds[0]);i++) ESP_ERROR_CHECK(esp_console_cmd_register(&cmds[i]));
}
