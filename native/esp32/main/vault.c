// Device-bound authenticated credentials. No key generation or eFuse writes.
// A separately provisioned read/write-protected HMAC_UP key is required.
#include "vault.h"
#include "config.h"
#include "matter.h"
#include "wifi.h"
#include "zigbee.h"
#include "esp_console.h"
#include "esp_efuse.h"
#include "esp_hmac.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_flash_encrypt.h"
#include "esp_secure_boot.h"
#include "mbedtls/gcm.h"
#include "nvs.h"
#include "nvs_flash.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <inttypes.h>

#define PART "lh_vault"
#define NS "boot"
#define KEY "credential"
#define PLAN_TTL_US (300LL * 1000000)
typedef struct {
    uint64_t revision;
    lh_wifi_credentials_t wifi;
    lh_matter_request_t matter;
} credentials_t;
_Static_assert(sizeof(credentials_t)==1448 && offsetof(credentials_t,matter)==112,"LHV1 credential format; bump version on layout change");
// AES-GCM authenticates both the record format and ciphertext. Version is
// independent of topology revision; unsupported formats fail closed.
typedef struct {
    uint8_t magic[4], nonce[12], tag[16], ciphertext[sizeof(credentials_t)];
} envelope_t;
_Static_assert(sizeof(envelope_t)==1480,"LHV1 envelope format");
static const uint8_t magic[4]={'L','H','V','1'};
static const char label[]="LightHome ESP32-C5 vault AES-256-GCM v1";
static bool storage_ready;
static envelope_t *candidate;
static uint64_t candidate_revision;
static int64_t staged_at;

static void discard(void) {
    if(candidate){lh_wipe(candidate,sizeof(*candidate));free(candidate);candidate=NULL;}
    staged_at=0;candidate_revision=0;
}
static bool protected_key(hmac_key_id_t *id) {
    unsigned count=0;
    for(int block=EFUSE_BLK_KEY0;block<EFUSE_BLK_KEY_MAX;block++){
        esp_efuse_block_t b=(esp_efuse_block_t)block;
        if(esp_efuse_get_key_purpose(b)==ESP_EFUSE_KEY_PURPOSE_HMAC_UP &&
           esp_efuse_get_key_dis_read(b) && esp_efuse_get_key_dis_write(b)){
            *id=(hmac_key_id_t)(block-EFUSE_BLK_KEY0);count++;
        }
    }
    return count==1; // ambiguous keys cannot silently select a different identity
}
static bool crypt(envelope_t *envelope,credentials_t *credentials,bool seal) {
    uint8_t key[32]={0};
    hmac_key_id_t id;
    bool ok=false;
    mbedtls_gcm_context gcm;
    mbedtls_gcm_init(&gcm);
    if(!protected_key(&id) || esp_hmac_calculate(id,label,sizeof(label)-1,key)!=ESP_OK ||
       mbedtls_gcm_setkey(&gcm,MBEDTLS_CIPHER_ID_AES,key,256)!=0) goto done;
    if(seal){
        // esp_random is true random when Wi-Fi radio is active. Never seal
        // during early boot or with only the pseudo-random source available.
        if(!lh_wifi_ready()) goto done;
        memcpy(envelope->magic,magic,sizeof(magic));
        esp_fill_random(envelope->nonce,sizeof(envelope->nonce));
        ok=mbedtls_gcm_crypt_and_tag(&gcm,MBEDTLS_GCM_ENCRYPT,sizeof(*credentials),
            envelope->nonce,sizeof(envelope->nonce),magic,sizeof(magic),
            (const unsigned char*)credentials,envelope->ciphertext,sizeof(envelope->tag),envelope->tag)==0;
    }else if(!memcmp(envelope->magic,magic,sizeof(magic))){
        ok=mbedtls_gcm_auth_decrypt(&gcm,sizeof(*credentials),envelope->nonce,sizeof(envelope->nonce),
            magic,sizeof(magic),envelope->tag,sizeof(envelope->tag),envelope->ciphertext,(unsigned char*)credentials)==0;
    }
done:
    lh_wipe(key,sizeof(key));mbedtls_gcm_free(&gcm);
    if(!ok && !seal)lh_wipe(credentials,sizeof(*credentials));
    return ok;
}
// 0 empty, 1 valid, -1 unavailable/corrupt/authentication failure.
static int load(credentials_t *out) {
    lh_wipe(out,sizeof(*out));
    hmac_key_id_t id;
    if(!storage_ready||!protected_key(&id))return -1;
    nvs_handle_t h;
    esp_err_t err=nvs_open_from_partition(PART,NS,NVS_READONLY,&h);
    if(err==ESP_ERR_NVS_NOT_FOUND)return 0;
    if(err!=ESP_OK)return -1;
    envelope_t *e=calloc(1,sizeof(*e));size_t size=sizeof(*e);
    int status=-1;
    if(e){
        err=nvs_get_blob(h,KEY,e,&size);
        if(err==ESP_ERR_NVS_NOT_FOUND)status=0;
        else if(err==ESP_OK&&size==sizeof(*e)&&crypt(e,out,false))status=1;
        lh_wipe(e,sizeof(*e));free(e);
    }
    nvs_close(h);return status;
}
static bool topology(const credentials_t *c,bool *zigbee) {
    uint8_t *data=malloc(LH_CONFIG_MAX);if(!data)return false;
    uint64_t rev=0;int len=lh_config_load(data,LH_CONFIG_MAX,&rev);
    bool ok=len>0 && rev==c->revision && c->matter.target_node==rev && c->matter.action==9 &&
            lh_config_boot_valid(data,len,c->matter.local_node,zigbee);
    free(data);return ok;
}
static bool decimal(const char *s,uint64_t max,uint64_t *out){
    if(!*s)return false;
    for(const char *p=s;*p;p++)if(*p<'0'||*p>'9')return false;
    errno=0;char *end;unsigned long long n=strtoull(s,&end,10);
    if(errno||*end||!n||n>max)return false;
    *out=n;return true;
}
static int plan(int argc,char **argv){
    discard();
    hmac_key_id_t id;
    if(argc!=4||!storage_ready||!protected_key(&id)||lh_matter_route_busy()||!lh_wifi_ready()){
        puts("Boot plan needs protected vault, active lab Wi-Fi and stopped controller.");
        return 1;
    }
    credentials_t *plain=calloc(1,sizeof(*plain));if(!plain)return 1;
    candidate=calloc(1,sizeof(*candidate));if(!candidate){free(plain);return 1;}
    uint64_t vendor;bool zigbee=false;
    if(!decimal(argv[1],UINT64_MAX,&plain->revision)||
       !decimal(argv[2],0xffffffefffffffffULL,&plain->matter.local_node)||
       !decimal(argv[3],65535,&vendor))goto fail;
    plain->matter.target_node=plain->revision;plain->matter.action=9;
    plain->matter.vendor=vendor;
    if(!topology(plain,&zigbee) || !lh_wifi_capture(&plain->wifi) ||
       !lh_matter_prompt_identity(&plain->matter) ||
       !lh_matter_validate_identity(&plain->matter) || !crypt(candidate,plain,true))goto fail;
    candidate_revision=plain->revision;
    lh_wipe(plain,sizeof(*plain));free(plain); // only ciphertext staged
    staged_at=esp_timer_get_time();
    printf("boot plan revision=%" PRIu64 " zigbee_resume=%d credentials=validated; apply explicitly to arm next boot (no restart)\n",candidate_revision,zigbee);
    return 0;
fail:
    lh_wipe(plain,sizeof(*plain));free(plain);
    discard();puts("Boot plan rejected; stored credentials unchanged.");return 1;
}
// A changed topology deliberately disarms old boot authorization; reuse the
// same authenticated identity only after an explicit new revision plan.
static int rebind(int argc,char **argv){
    discard();
    uint64_t expected;bool zigbee=false;
    if(argc!=2||!decimal(argv[1],UINT64_MAX,&expected)||lh_matter_route_busy()||!lh_wifi_ready())return 1;
    credentials_t *plain=calloc(1,sizeof(*plain));if(!plain)return 1;
    bool ok=load(plain)==1;
    if(ok){
        plain->revision=expected;plain->matter.target_node=expected;
        candidate=calloc(1,sizeof(*candidate));
        ok=candidate&&topology(plain,&zigbee)&&crypt(candidate,plain,true);
    }
    lh_wipe(plain,sizeof(*plain));free(plain);
    if(!ok){discard();puts("Cannot rebind stored credentials to requested topology.");return 1;}
    candidate_revision=expected;staged_at=esp_timer_get_time();
    printf("boot plan revision=%" PRIu64 " zigbee_resume=%d reuse_authenticated_credentials=1; apply explicitly (no restart)\n",expected,zigbee);
    return 0;
}
static int apply(int argc,char **argv){
    uint64_t expected;bool zigbee=false;
    if(argc!=2||!candidate||!decimal(argv[1],UINT64_MAX,&expected)||expected!=candidate_revision||
       esp_timer_get_time()-staged_at>PLAN_TTL_US||lh_matter_route_busy()){
        discard();puts("Boot plan stale or unavailable.");return 1;
    }
    credentials_t *plain=calloc(1,sizeof(*plain));
    if(!plain){discard();return 1;}
    bool valid=crypt(candidate,plain,false)&&plain->revision==expected&&topology(plain,&zigbee);
    lh_wipe(plain,sizeof(*plain));free(plain);
    if(!valid){discard();puts("Boot plan no longer matches topology.");return 1;}
    nvs_handle_t h;
    esp_err_t err=nvs_open_from_partition(PART,NS,NVS_READWRITE,&h);
    if(err==ESP_OK){
        err=nvs_set_blob(h,KEY,candidate,sizeof(*candidate));
        if(err==ESP_OK)err=nvs_commit(h);
        nvs_close(h);
    }
    discard();
    if(err!=ESP_OK){puts("Encrypted boot apply failed; inspect boot-status.");return 1;}
    puts("Encrypted credentials saved; automatic startup armed for matching revision on next boot.");
    return 0;
}
static int cancel(int argc,char **argv){(void)argv;if(argc!=1)return 1;discard();return 0;}
static int disable(int argc,char **argv){
    (void)argv;if(argc!=1||!storage_ready)return 1;discard();
    nvs_handle_t h;esp_err_t err=nvs_open_from_partition(PART,NS,NVS_READWRITE,&h);
    if(err==ESP_OK){err=nvs_erase_key(h,KEY);if(err==ESP_ERR_NVS_NOT_FOUND)err=ESP_OK;
        if(err==ESP_OK)err=nvs_commit(h);
        nvs_close(h);}
    puts(err==ESP_OK?"Automatic startup disabled; stored credential record removed. Running tasks unchanged.":"Could not disable boot record.");
    return err!=ESP_OK;
}
static int status(int argc,char **argv){
    (void)argv;if(argc!=1)return 1;
    hmac_key_id_t id;bool key=protected_key(&id);
    credentials_t *c=calloc(1,sizeof(*c));if(!c)return 1;
    int state=load(c);bool zigbee=false;
    bool armed=state==1&&topology(c,&zigbee);
    printf("vault_available=%d protected_hmac_key=%d flash_encryption=%d secure_boot=%d record=%d armed=%d\n",
           storage_ready,key,esp_flash_encryption_enabled(),esp_secure_boot_enabled(),state,armed);
    lh_wipe(c,sizeof(*c));free(c);return 0;
}
// Hardware-only crypto and entropy smoke test. Never touches NVS or uses
// the stored identity; run after explicitly provisioning the dedicated key.
static int self_test(int argc,char **argv){
    (void)argv;if(argc!=1||lh_matter_route_busy())return 1;
    credentials_t *plain=calloc(1,sizeof(*plain)),*decoded=calloc(1,sizeof(*decoded));
    envelope_t *first=calloc(1,sizeof(*first)),*second=calloc(1,sizeof(*second));
    bool ok=false;
    if(plain&&decoded&&first&&second){
        plain->revision=1;memcpy(plain->wifi.ssid,"synthetic",10);
        memset(plain->matter.key,0x53,sizeof(plain->matter.key));
        ok=crypt(first,plain,true)&&crypt(second,plain,true)&&
            memcmp(first->nonce,second->nonce,sizeof(first->nonce))!=0&&
            crypt(first,decoded,false)&&!memcmp(plain,decoded,sizeof(*plain));
        if(ok){first->tag[0]^=1;ok=!crypt(first,decoded,false);}
    }
    if(plain){lh_wipe(plain,sizeof(*plain));free(plain);}
    if(decoded){lh_wipe(decoded,sizeof(*decoded));free(decoded);}
    if(first){lh_wipe(first,sizeof(*first));free(first);}
    if(second){lh_wipe(second,sizeof(*second));free(second);}
    printf("vault-self-test=%s (no persistent writes)\n",ok?"passed":"failed");
    return !ok;
}
void lh_vault_autostart(void){
    credentials_t *c=calloc(1,sizeof(*c));if(!c)return;
    bool zigbee=false;
    if(load(c)!=1||!topology(c,&zigbee))goto done;
    if(!lh_wifi_start_saved(&c->wifi)){puts("Auto startup: Wi-Fi driver initialization failed; not starting controller.");goto done;}
    if(zigbee&&lh_zigbee_resume()!=ESP_OK){puts("Auto startup: Zigbee resume unavailable; Zigbee lamps remain offline.");}
    puts(lh_matter_start_saved(&c->matter)?"Auto startup: connecting to saved topology.":"Auto startup: controller task allocation failed.");
done:
    lh_wipe(c,sizeof(*c));free(c);
}
void lh_vault_register_console(void){
    storage_ready=nvs_flash_init_partition(PART)==ESP_OK;
    const esp_console_cmd_t cmds[]={
        {.command="vault-self-test",.help="Test hardware HMAC/AES-GCM with synthetic data; no persistent writes",.func=self_test},
        {.command="boot-status",.help="Inspect encrypted boot vault and revision match (no secrets)",.func=status},
        {.command="boot-plan",.help="Stage current lab Wi-Fi and hidden fabric credentials REV NODE VENDOR",.func=plan},
        {.command="boot-rebind-plan",.help="Stage existing encrypted identity for new topology REV",.func=rebind},
        {.command="boot-apply",.help="Commit planned encrypted credentials against expected revision; arm next boot",.func=apply},
        {.command="boot-cancel",.help="Wipe staged credential plan",.func=cancel},
        {.command="boot-disable",.help="Remove persisted boot credential record, leave topology and active tasks",.func=disable},
    };
    for(unsigned i=0;i<sizeof(cmds)/sizeof(cmds[0]);i++)ESP_ERROR_CHECK(esp_console_cmd_register(&cmds[i]));
}
