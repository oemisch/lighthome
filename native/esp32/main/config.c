// Configuration only: no Wi-Fi secrets, Matter key, setup code or fabric data.
// Single NVS blob pairs revision and exact JSON. NVS commit is required before
// reporting success; errors never erase existing partitions.
#include "config.h"
#include "wifi.h"
#include "matter.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <inttypes.h>
#include "esp_console.h"
#include "nvs.h"
#include "nvs_flash.h"

#define PART "lh_config"
#define NS "topology"
#define KEY "current"
#define HEADER 12
static bool available;
static uint8_t *candidate;
static size_t candidate_len;
static uint64_t candidate_base;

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
    err=nvs_get_blob(handle,KEY,record,&len);
    nvs_close(handle);
    int result=-1;
    if (err==ESP_OK && len>HEADER && !memcmp(record,"LHC1",4) &&
        get_revision(record)!=0 && lh_config_validate(record+HEADER,len-HEADER)) {
        *revision=get_revision(record);
        memcpy(out,record+HEADER,len-HEADER);
        result=(int)(len-HEADER);
    }
    free(record);
    return result;
}
static void discard(void) {free(candidate);candidate=NULL;candidate_len=0;candidate_base=0;}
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
static int plan(int argc,char **argv) {
    (void)argv;
    if (argc!=1 || !available || lh_matter_route_busy()) return 1;
    discard();
    uint8_t *current=malloc(LH_CONFIG_MAX);
    candidate=calloc(1,LH_CONFIG_MAX+1);
    if (!current||!candidate) goto failed;
    uint64_t rev=0;int n=lh_config_load(current,LH_CONFIG_MAX,&rev);
    if (n<0 || !lh_hidden_input("Candidate topology JSON (single line)",(char*)candidate,LH_CONFIG_MAX+1)) goto failed;
    candidate_len=strlen((char*)candidate);
    uint8_t lamps,wheels;
    if (!lh_config_summary(candidate,candidate_len,&lamps,&wheels)) goto failed;
    candidate_base=rev;
    bool changed=(size_t)n!=candidate_len || memcmp(current,candidate,candidate_len)!=0;
    printf("config plan base=%" PRIu64 " changed=%u lamps=%u wheels=%u diff.colorProfile=%u\n",
           rev,changed,lamps,wheels,lh_config_color_changed(n?current:NULL,n,candidate,candidate_len));
    uint8_t effective[512];
    size_t effective_len=lh_config_effective_color(candidate,candidate_len,effective,sizeof(effective));
    if (!effective_len) goto failed;
    printf("effective.colorProfile=");fwrite(effective,1,effective_len,stdout);puts("");
    puts("Candidate topology to be applied:");
    fwrite(candidate,1,candidate_len,stdout);puts("");
    free(current);
    if(!changed) discard();
    return 0;
failed:
    free(current);discard();puts("Configuration rejected; existing revision unchanged.");return 1;
}
static int apply(int argc,char **argv) {
    uint64_t expected;
    if (argc!=2 || !available || !candidate || lh_matter_route_busy() ||
        !parse_revision(argv[1],&expected) || expected!=candidate_base || expected==UINT64_MAX) return 1;
    uint8_t *old=malloc(LH_CONFIG_MAX);
    if (!old) return 1;
    uint64_t actual;
    int n=lh_config_load(old,LH_CONFIG_MAX,&actual);
    free(old);
    if (n<0 || actual!=expected) {discard();puts("Stale revision; replan.");return 1;}
    size_t len=HEADER+candidate_len;
    uint8_t *record=malloc(len);
    if (!record) return 1;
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
    discard();
    if(err!=ESP_OK) {puts("Commit failed; inspect stored revision.");return 1;}
    printf("config applied revision=%" PRIu64 "; controller remains stopped\n",expected+1);
    return 0;
}
static int cancel(int argc,char **argv){(void)argv;if(argc!=1)return 1;discard();return 0;}
void lh_config_register_console(void) {
    available=nvs_flash_init_partition(PART)==ESP_OK;
    if (!available) puts("Topology partition unavailable; bench mode still available. No erase attempted.");
    const esp_console_cmd_t cmds[]={
        {.command="config-show",.help="Read persistent topology and revision",.func=show},
        {.command="config-plan",.help="Validate and stage candidate topology JSON",.func=plan},
        {.command="config-apply",.help="Commit planned topology against expected revision",.func=apply},
        {.command="config-cancel",.help="Discard staged candidate",.func=cancel}
    };
    for(unsigned i=0;i<sizeof(cmds)/sizeof(cmds[0]);i++) ESP_ERROR_CHECK(esp_console_cmd_register(&cmds[i]));
}
