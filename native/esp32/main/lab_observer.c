// Explicit bench-only exception. One isolated operational identity in
// plaintext NVS. Never import an issuer, pairing code, or Wi-Fi password.
#include "lab_observer.h"
#include "config.h"
#include "matter.h"
#include "wifi.h"
#include "vault.h"
#include "esp_console.h"
#include "esp_timer.h"
#include "nvs.h"
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define OBS_NS "lh_lab_reader"
#define OBS_KEY "single_v1"
#define OBS_ACTION 14
#define OBS_TTL_US 300000000LL

typedef struct {
    uint64_t revision,local,peer,vendor;
    uint8_t digest[32];
} obs_plan_t;
typedef struct {
    obs_plan_t plan;
    lh_matter_request_t request;
} obs_record_t;
_Static_assert(sizeof(obs_record_t)==1400,"version lab reader record on layout change");
static obs_plan_t staged;
static int64_t staged_us;

static void release_record(obs_record_t *r) {
    if(r){lh_wipe(r,sizeof(*r));free(r);}
}

static bool obs_number(const char *s,uint64_t max,uint64_t *value) {
    if(!s || !*s || *s=='0' || strspn(s,"0123456789")!=strlen(s))return false;
    errno=0;
    *value=strtoull(s,NULL,10);
    return !errno && *value && *value<=max;
}

static bool topology_digest(const obs_plan_t *p,uint8_t out[32]) {
    uint64_t rev=0;
    uint8_t *bytes=malloc(LH_CONFIG_MAX);
    if(!bytes)return false;
    int n=lh_config_load(bytes,LH_CONFIG_MAX,&rev);
    bool ok=n>0 && n<=LH_CONFIG_MAX && rev==p->revision &&
        lh_config_observer_valid(bytes,(size_t)n,p->local,p->peer) &&
        lh_plan_digest(bytes,(size_t)n,out);
    free(bytes);
    return ok;
}

// 0 absent, 1 exact record, negative on errors including malformed data.
static int obs_read(obs_record_t *r) {
    nvs_handle_t h;
    esp_err_t err=nvs_open_from_partition("nvs",OBS_NS,NVS_READONLY,&h);
    if(err==ESP_ERR_NVS_NOT_FOUND)return 0;
    if(err!=ESP_OK)return -1;
    size_t n=sizeof(*r);
    err=nvs_get_blob(h,OBS_KEY,r,&n);
    nvs_close(h);
    if(err==ESP_ERR_NVS_NOT_FOUND)return 0;
    return err==ESP_OK && n==sizeof(*r)?1:-1;
}

static bool obs_header(const obs_record_t *r) {
    const obs_plan_t *p=&r->plan;
    const lh_matter_request_t *m=&r->request;
    return p->revision && m->action==OBS_ACTION && m->target_node==p->revision &&
        m->local_node==p->local && m->peer_node==p->peer && m->vendor==p->vendor &&
        p->local && p->peer && p->local!=p->peer && p->vendor &&
        m->noc_len && m->root_len && m->noc_len<=LH_CERT_MAX &&
        m->root_len<=LH_CERT_MAX && m->icac_len<=LH_CERT_MAX;
}

static bool obs_matches(const obs_record_t *r) {
    uint8_t digest[32];
    return obs_header(r) && topology_digest(&r->plan,digest) &&
        !memcmp(digest,r->plan.digest,sizeof(digest));
}

// Keep the original NVS record immutable. Only an unchanged single-lamp
// document or its exact projection from Zigbee additions can use this key.
static bool accepted(const obs_record_t *r,const uint8_t *data,size_t n,uint64_t rev) {
    const obs_plan_t *p=&r->plan;
    if(!obs_header(r) || rev<p->revision || !data || !n || n>LH_CONFIG_MAX)return false;
    if(rev>p->revision)
        return lh_config_observer_extension(data,n,p->local,p->peer,rev-p->revision,p->digest);
    uint8_t digest[32];
    return lh_config_observer_valid(data,n,p->local,p->peer) &&
        lh_plan_digest(data,n,digest) && !memcmp(digest,p->digest,sizeof(digest));
}

bool lh_lab_observer_bound(const uint8_t *data,size_t len,uint64_t revision,
                           uint64_t local,uint64_t peer) {
    obs_record_t *r=calloc(1,sizeof(*r));
    bool ok=r && lh_vault_allows_lab_observer() && obs_read(r)==1 &&
        r->plan.local==local && r->plan.peer==peer && accepted(r,data,len,revision);
    release_record(r);
    return ok;
}

static uint64_t usable_revision(const obs_record_t *r) {
    if(!lh_vault_allows_lab_observer() || !lh_wifi_lab_saved())return 0;
    uint8_t *bytes=malloc(LH_CONFIG_MAX);
    if(!bytes)return 0;
    uint64_t rev=0;
    int n=lh_config_load(bytes,LH_CONFIG_MAX,&rev);
    bool ok=n>0 && accepted(r,bytes,(size_t)n,rev);
    free(bytes);
    return ok?rev:0;
}

static bool prepare_observer(char **argv,obs_plan_t *p) {
    if(lh_matter_route_busy() || !lh_wifi_ready() || !lh_wifi_lab_saved() ||
       !lh_vault_allows_lab_observer() ||
       !obs_number(argv[1],UINT64_MAX,&p->revision) ||
       !obs_number(argv[2],0xffffffefffffffffULL,&p->local) ||
       !obs_number(argv[3],0xffffffefffffffffULL,&p->peer) || p->peer==p->local ||
       !obs_number(argv[4],65535,&p->vendor) || !topology_digest(p,p->digest))return false;
    obs_record_t *old=calloc(1,sizeof(*old));
    bool absent=old && obs_read(old)==0;
    release_record(old);
    return absent;
}

static void obs_hex(const obs_plan_t *p,char hex[65]) {
    for(unsigned i=0;i<32;++i)snprintf(hex+2*i,3,"%02x",(unsigned)p->digest[i]);
}

static int observer_plan(int argc,char **argv) {
    staged=(obs_plan_t){0};
    obs_plan_t p={0};
    if(argc!=5 || !prepare_observer(argv,&p))return 1;
    staged=p;
    staged_us=esp_timer_get_time();
    char hex[65];obs_hex(&p,hex);
    printf("lab_reader_plan revision=%" PRIu64 " plaintext=1 lamps=1 wheels=0 readonly=1 topology=%s\n",p.revision,hex);
    return 0;
}

static int observer_apply(int argc,char **argv) {
    obs_plan_t expected=staged,p={0};
    staged=(obs_plan_t){0};
    int64_t age=esp_timer_get_time()-staged_us;
    if(argc!=6 || !expected.revision || age<0 || age>=OBS_TTL_US ||
       !prepare_observer(argv,&p) || memcmp(&expected,&p,sizeof(p)))return 1;
    char hex[65];obs_hex(&p,hex);
    if(strcmp(argv[5],hex) || !lh_matter_maintenance_begin())return 1;
    obs_record_t *r=calloc(1,sizeof(*r)),*check=calloc(1,sizeof(*check));
    bool ok=false;
    if(!r || !check)goto done;
    r->plan=p;
    lh_matter_request_t *m=&r->request;
    m->action=OBS_ACTION;m->target_node=p.revision;m->local_node=p.local;
    m->peer_node=p.peer;m->vendor=(uint16_t)p.vendor;
    puts("Plaintext lab observer only. Never enter household controller keys.");
    if(!lh_matter_prompt_identity(m) || !lh_wifi_ready() ||
       !lh_matter_validate_identity(m) || !obs_matches(r) ||
       !lh_vault_allows_lab_observer() || obs_read(check)!=0 ||
       esp_timer_get_time()-staged_us>=OBS_TTL_US)goto done;
    nvs_handle_t h;
    if(nvs_open_from_partition("nvs",OBS_NS,NVS_READWRITE,&h)!=ESP_OK)goto done;
    ok=nvs_set_blob(h,OBS_KEY,r,sizeof(*r))==ESP_OK && nvs_commit(h)==ESP_OK;
    nvs_close(h);
    ok=ok && obs_read(check)==1 && !memcmp(check,r,sizeof(*r));
done:
    release_record(check);release_record(r);
    lh_matter_maintenance_end();
    puts(ok?"lab_reader_saved=1 plaintext=1 readonly=1 start=next_boot":"Lab observer save unconfirmed. Check matter-lab-status.");
    return !ok;
}

static int observer_status(int argc,char **argv) {
    (void)argv;
    if(argc!=1)return 1;
    obs_record_t *r=calloc(1,sizeof(*r));
    if(!r)return 1;
    int state=obs_read(r);
    uint64_t current=state==1 ? usable_revision(r):0;
    bool armed=current!=0;
    printf("lab_reader_saved=%d armed=%d revision=%" PRIu64 " readonly=1\n",
           state,armed,state==1?r->plan.revision:0);
    if(armed && current!=r->plan.revision)
        printf("lab_reader_topology=%" PRIu64 " zigbee_lamps=%" PRIu64 "\n",current,current-r->plan.revision);
    release_record(r);
    return state<0;
}

static int observer_forget(int argc,char **argv) {
    (void)argv;
    if(argc!=1 || lh_matter_route_busy())return 1;
    staged=(obs_plan_t){0};
    nvs_handle_t h;
    if(nvs_open_from_partition("nvs",OBS_NS,NVS_READWRITE,&h)!=ESP_OK)return 1;
    esp_err_t err=nvs_erase_key(h,OBS_KEY);
    bool ok=(err==ESP_OK || err==ESP_ERR_NVS_NOT_FOUND) && nvs_commit(h)==ESP_OK;
    nvs_close(h);
    obs_record_t *check=calloc(1,sizeof(*check));
    ok=ok && check && obs_read(check)==0;
    release_record(check);
    if(ok)puts("lab_reader_saved=0");
    return !ok;
}

// A probe mode is requested only in RAM. The controller consumes it once.
static bool launch_observer(uint64_t expected,uint8_t probe) {
    if(lh_matter_route_busy())return false;
    obs_record_t *r=calloc(1,sizeof(*r));
    if(!r)return false;
    int state=obs_read(r);
    uint64_t rev=state==1 ? usable_revision(r):0;
    bool ok=rev && (!expected || expected==rev) && (probe!=2 || rev>r->plan.revision);
    if(ok){
        r->request.target_node=rev;
        r->request.target_position=probe;
        ok=lh_matter_start_saved(&r->request);
    }
    if(state && !ok)puts("Lab reader inactive. Inspect matter-lab-status.");
    release_record(r);
    return ok;
}

void lh_lab_observer_autostart(void) {
    (void)launch_observer(0,0);
}

static int observer_start(int argc,char **argv) {
    uint64_t rev;
    if((argc!=2 && argc!=3) || !obs_number(argv[1],UINT64_MAX,&rev) || !lh_wifi_ready())return 1;
    uint8_t probe=0;
    if(argc==3){
        if(!strcmp(argv[2],"loopback"))probe=1;
        else if(!strcmp(argv[2],"zigbee"))probe=2;
        else return 1;
    }
    if(!launch_observer(rev,probe))return 1;
    printf("lab_reader_start revision=%" PRIu64 " probe=%u readonly=1\n",rev,probe);
    return 0;
}

void lh_lab_observer_register_console(void) {
    const esp_console_cmd_t cmds[]={
        {.command="matter-lab-start",.help="Resume saved reader REV [loopback|zigbee], no reboot",.func=observer_start},
        {.command="matter-lab-plan",.help="Plaintext single RGB reader only: REV LOCAL PEER VENDOR",.func=observer_plan},
        {.command="matter-lab-apply",.help="Save plaintext lab reader: REV LOCAL PEER VENDOR TOPOLOGY_HASH",.func=observer_apply},
        {.command="matter-lab-status",.help="Check plaintext lab reader binding",.func=observer_status},
        {.command="matter-lab-forget",.help="Remove plaintext lab reader after matter-stop",.func=observer_forget},
    };
    for(unsigned i=0;i<sizeof(cmds)/sizeof(cmds[0]);i++)ESP_ERROR_CHECK(esp_console_cmd_register(&cmds[i]));
}
