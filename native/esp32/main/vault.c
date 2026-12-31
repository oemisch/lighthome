// Device-bound authenticated credentials. No hardware-key generation or eFuse writes.
// A separately provisioned read/write-protected HMAC_UP key is required.
#include "vault.h"
#include "hub_claim.h"
#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#else
#include <arpa/inet.h>
#endif
#include "config.h"
#include "matter.h"
#include "peer_journal.h"
#include "wifi.h"
#include "zigbee.h"
#include "esp_console.h"
#include "esp_efuse.h"
#include "esp_hmac.h"
#include <stdatomic.h>
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_flash_encrypt.h"
#include "esp_secure_boot.h"
#include "mbedtls/gcm.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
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
#define NEXT_KEY "boot_next"
static atomic_flag boot_writer=ATOMIC_FLAG_INIT;
#define PLAN_TTL_US (300LL * 1000000)
typedef struct {
    uint64_t revision;
    lh_wifi_credentials_t wifi;
    lh_matter_request_t matter;
    uint8_t topology_hash[32];
} credentials_t;
#define LEGACY_CREDENTIAL_SIZE 1448u
#define LEGACY_ENVELOPE_SIZE (32u+LEGACY_CREDENTIAL_SIZE)
_Static_assert(sizeof(credentials_t)==1480 && offsetof(credentials_t,matter)==112 &&
    offsetof(credentials_t,topology_hash)==LEGACY_CREDENTIAL_SIZE,"LHV3 credential format; bump version on layout change");
// AES-GCM authenticates both the record format and ciphertext. Version is
// independent of topology revision; unsupported formats fail closed.
typedef struct {
    uint8_t magic[4], nonce[12], tag[16], ciphertext[sizeof(credentials_t)];
} envelope_t;
_Static_assert(sizeof(envelope_t)==1512,"LHV3 envelope format");
// The original boot envelope did not authenticate whether its identity
// came from the owned issuer or an external controller. New records have
// separate authenticated format and HMAC domain, and bind exact topology
// contents as well as revision. Older formats load only for reauthorization.
enum {BOOT_LEGACY=1, BOOT_IMPORTED=2, BOOT_OWNED=3};
static const uint8_t legacy_magic[4]={'L','H','V','1'};
static const char legacy_label[]="LightHome ESP32-C5 vault AES-256-GCM v1";
static const uint8_t imported_v2_magic[4]={'L','H','V','2'};
static const char imported_v2_label[]="LightHome ESP32-C5 imported boot AES-256-GCM v2";
static const uint8_t owned_boot_v2_magic[4]={'L','H','O','2'};
static const char owned_boot_v2_label[]="LightHome ESP32-C5 owned boot AES-256-GCM v2";
static const uint8_t imported_magic[4]={'L','H','V','3'};
static const char imported_label[]="LightHome ESP32-C5 imported boot AES-256-GCM v3";
static const uint8_t owned_boot_magic[4]={'L','H','O','3'};
static const char owned_boot_label[]="LightHome ESP32-C5 owned boot AES-256-GCM v3";
static bool storage_ready;
static envelope_t *candidate;
static uint64_t candidate_revision;
static int64_t staged_at;

static void discard(void) {
    if(candidate){lh_wipe(candidate,sizeof(*candidate));free(candidate);candidate=NULL;}
    staged_at=0;candidate_revision=0;
}
static int64_t plan_remaining_us(void){
    if(!candidate)return 0;
    int64_t now=esp_timer_get_time();
    if(now<staged_at||now-staged_at>=PLAN_TTL_US)return 0;
    return PLAN_TTL_US-(now-staged_at);
}
// Hash the randomized authenticated ciphertext, never plaintext credentials.
// This opaque ID is for binding explicit operator review to an exact plan.
static bool plan_hex(const void *data,size_t len,char out[65]){
    static const char hex[]="0123456789abcdef";
    uint8_t hash[32];
    if(!data||!lh_plan_digest(data,len,hash))return false;
    for(size_t i=0;i<32;i++){out[i*2]=hex[hash[i]>>4];out[i*2+1]=hex[hash[i]&15];}
    out[64]=0;
    return true;
}
static bool boot_plan_id(char out[65]){
    return plan_hex(candidate,sizeof(*candidate),out);
}
static int publish_plan(uint64_t revision,bool zigbee,const char *description){
    char id[65];
    if(!boot_plan_id(id)){discard();return 1;}
    candidate_revision=revision;
    printf("boot plan revision=%" PRIu64 " zigbee_resume=%d %s plan_id=%s; apply explicitly (no restart)\n",revision,zigbee,description,id);
    puts("Boot plan expires in 5 minutes. Use boot-apply REVISION PLAN_ID.");
    staged_at=esp_timer_get_time();
    return 0;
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
// Distinct record magic and HMAC domain prevent boot/issuer substitution.
static bool crypt_record(uint8_t *header,uint8_t *ciphertext,void *plain,size_t len,
                         const uint8_t format[4],const char *domain,bool seal) {
    uint8_t key[32]={0};
    hmac_key_id_t id;
    bool ok=false;
    mbedtls_gcm_context gcm;
    mbedtls_gcm_init(&gcm);
    if(!protected_key(&id) || esp_hmac_calculate(id,domain,strlen(domain),key)!=ESP_OK ||
       mbedtls_gcm_setkey(&gcm,MBEDTLS_CIPHER_ID_AES,key,256)!=0) goto done;
    if(seal){
        if(!lh_wifi_ready()) goto done;
        memcpy(header,format,4);
        esp_fill_random(header+4,12);
        ok=mbedtls_gcm_crypt_and_tag(&gcm,MBEDTLS_GCM_ENCRYPT,len,
            header+4,12,format,4,plain,ciphertext,16,header+16)==0;
    }else if(!memcmp(header,format,4)){
        ok=mbedtls_gcm_auth_decrypt(&gcm,len,header+4,12,format,4,
            header+16,16,ciphertext,plain)==0;
    }
done:
    lh_wipe(key,sizeof(key));mbedtls_gcm_free(&gcm);
    if(!ok && !seal)lh_wipe(plain,len);
    return ok;
}
// A single authenticated snapshot for the accessory side of the bridge.
// Never reuse the boot controller or issuer envelope, even on the same board.
#define BRIDGE_KEY "bridge_v1"
#define BRIDGE_MAX 8192u
#define ACCESSORY_KEY "bridge_id_v1"
#define PROBE_KEY "bridge_probe"
#define HOMEKIT_KEY "hap_v1"
typedef struct {
    const char *key;
    uint8_t magic[4];
    const char *domain;
} bridge_slot_t;
static const bridge_slot_t bridge_slot={BRIDGE_KEY,{'L','H','B','V'},"LightHome/Matter/bridge/v1"};
#ifdef LIGHTHOME_HUB_BOOT_LAB
static const bridge_slot_t owner_slot={"hub_server",{'L','H','S','2'},"LightHome/hub/server/v2"};
static const bridge_slot_t floor_slot={"hub_floor",{'L','H','T','2'},"LightHome/hub/time/v2"};
static const bridge_slot_t revoke_slot={"hub_revoke",{'L','H','R','2'},"LightHome/hub/revoke/v2"};
#endif
static const bridge_slot_t phone_slot={"phone_profile",{'L','H','P','3'},"LightHome/phone/profile/v1"};
static const bridge_slot_t phone_time={"phone_floor",{'L','H','T','3'},"LightHome/phone/time/v1"};
static const bridge_slot_t phone_revoked={"phone_revoke",{'L','H','R','3'},"LightHome/phone/revoked/v1"};
static const bridge_slot_t power_slot={"phone_power",{'L','H','W','1'},"LightHome/phone/power/v1"};
static const bridge_slot_t homekit_slot={HOMEKIT_KEY,{'L','H','K','1'},"LightHome/HomeKit/snapshot/v1"};
static const bridge_slot_t accessory_slot={ACCESSORY_KEY,{'L','H','I','1'},"LightHome/Matter/accessory-identity/v1"};
static atomic_flag accessory_busy=ATOMIC_FLAG_INIT;
static const bridge_slot_t probe_slot={PROBE_KEY,{'L','H','B','P'},"LightHome/Matter/bridge-probe/v1"};
// NVS has no create-only operation. Serialize probe mutations without blocking.
static atomic_flag probe_busy=ATOMIC_FLAG_INIT;

static int bridge_load_bound(const bridge_slot_t *slot,uint8_t *out,size_t cap,uint8_t *binding){
    hmac_key_id_t id;
    if(!out || !cap || cap>BRIDGE_MAX)return -1;
    lh_wipe(out,cap);
    if(!storage_ready || !protected_key(&id))return -1;
    nvs_handle_t h;
    esp_err_t err=nvs_open_from_partition(PART,NS,NVS_READONLY,&h);
    if(err==ESP_ERR_NVS_NOT_FOUND)return 0;
    if(err!=ESP_OK)return -1;
    uint8_t *sealed=malloc(cap+32);
    int result=-1;
    if(sealed){
        size_t size=cap+32;
        err=nvs_get_blob(h,slot->key,sealed,&size);
        if(err==ESP_ERR_NVS_NOT_FOUND)result=0;
        else if(err==ESP_OK && size>32 && size<=cap+32 &&
            crypt_record(sealed,sealed+32,out,size-32,slot->magic,slot->domain,false)){
            // Authenticated format, fresh nonce and GCM tag identify this
            // exact creation, even when the plaintext is reused.
            if(binding)memcpy(binding,sealed,32);
            result=(int)(size-32);
        }
        lh_wipe(sealed,cap+32);free(sealed);
    }
    nvs_close(h);
    return result;
}

static int bridge_load(const bridge_slot_t *slot,uint8_t *out,size_t cap){
    return bridge_load_bound(slot,out,cap,NULL);
}

static bool bridge_save(const bridge_slot_t *slot,const uint8_t *data,size_t len){
    if(!storage_ready || !data || !len || len>BRIDGE_MAX)return false;
    uint8_t *sealed=malloc(len+32);
    if(!sealed)return false;
    bool ok=false;
    nvs_handle_t h;
    if(crypt_record(sealed,sealed+32,(void*)data,len,slot->magic,slot->domain,true) &&
       nvs_open_from_partition(PART,NS,NVS_READWRITE,&h)==ESP_OK){
        size_t size=0;
        if(slot==&bridge_slot || slot==&homekit_slot || slot==&phone_time || slot==&power_slot ||
#ifdef LIGHTHOME_HUB_BOOT_LAB
           slot==&floor_slot ||
#endif
           nvs_get_blob(h,slot->key,NULL,&size)==ESP_ERR_NVS_NOT_FOUND)
            ok=nvs_set_blob(h,slot->key,sealed,len+32)==ESP_OK && nvs_commit(h)==ESP_OK;
        nvs_close(h);
    }
    lh_wipe(sealed,len+32);free(sealed);
    return ok;
}

// Only the checked factory importer calls this. Never replace an existing
// identity, including when its record cannot be decrypted.
bool lh_accessory_create(const uint8_t *data,size_t len){
    if(atomic_flag_test_and_set(&accessory_busy))return false;
    bool ok=bridge_save(&accessory_slot,data,len);
    atomic_flag_clear(&accessory_busy);
    return ok;
}
int lh_accessory_load(uint8_t *out,size_t cap){
    return bridge_load(&accessory_slot,out,cap);
}

int lh_bridge_vault_load(uint8_t *out,size_t cap){
    return bridge_load(&bridge_slot,out,cap);
}
bool lh_bridge_vault_save(const uint8_t *data,size_t len){
    return bridge_save(&bridge_slot,data,len);
}
// Only homekit_store.c owns this record. The authenticated snapshot keeps
// the accessory identity and its controllers together across power loss.
int lh_homekit_vault_load(uint8_t *out,size_t cap){
    return bridge_load(&homekit_slot,out,cap);
}
bool lh_homekit_vault_save(const uint8_t *data,size_t len){
    return bridge_save(&homekit_slot,data,len);
}
int lh_bridge_probe_load(uint8_t *out,size_t cap){
    return bridge_load(&probe_slot,out,cap);
}
bool lh_bridge_probe_save(const uint8_t *data,size_t len){
    if(atomic_flag_test_and_set(&probe_busy))return false;
    bool ok=bridge_save(&probe_slot,data,len);
    atomic_flag_clear(&probe_busy);
    return ok;
}
bool lh_bridge_probe_clear(void){
    if(!storage_ready || atomic_flag_test_and_set(&probe_busy))return false;
    nvs_handle_t h;
    bool ok=false;
    if(nvs_open_from_partition(PART,NS,NVS_READWRITE,&h)==ESP_OK){
        esp_err_t err=nvs_erase_key(h,PROBE_KEY);
        ok=err==ESP_ERR_NVS_NOT_FOUND || (err==ESP_OK && nvs_commit(h)==ESP_OK);
        nvs_close(h);
    }
    atomic_flag_clear(&probe_busy);
    return ok;
}

// A distinct create-only slot, independent of the bridge and boot identity.
// The USB REPL is the only provisioning path. No network request can enroll.
static const bridge_slot_t admin_slot={"admin_psk",{'L','H','A','1'},"LightHome/admin-psk/v1"};
bool lh_admin_key(uint8_t out[32]){
    if(!out)return false;
    if(bridge_load(&admin_slot,out,32)==32)return true;
    lh_wipe(out,32);
    return false;
}
static int provision_admin(int argc,char **argv){
    (void)argv;
    char hex[65]={0};
    uint8_t key[32]={0},check[32]={0};
    bool ok=argc==1 && lh_wifi_ready() && bridge_load(&admin_slot,check,32)==0 &&
        lh_hidden_input("Admin PSK",hex,sizeof(hex)) && strlen(hex)==64;
    unsigned different=0;
    for(size_t i=0;ok && i<64;i++){
        unsigned char c=hex[i];
        if(c>='0' && c<='9')c-='0';
        else if(c>='a' && c<='f')c=c-'a'+10;
        else {ok=false;break;}
        key[i/2]=(uint8_t)((key[i/2]<<4)|c);
        if(i%2)different|=key[i/2]^key[0];
    }
    ok=ok && different && bridge_save(&admin_slot,key,32) &&
        lh_admin_key(check) && !memcmp(check,key,32);
    lh_wipe(hex,sizeof(hex));lh_wipe(key,sizeof(key));lh_wipe(check,sizeof(check));
    printf("admin_saved=%d\n",ok);
    return !ok;
}

static bool boot_crypt(envelope_t *e,credentials_t *c,int kind,bool seal){
    const uint8_t *format=kind==BOOT_IMPORTED?imported_magic:kind==BOOT_OWNED?owned_boot_magic:NULL;
    const char *domain=kind==BOOT_IMPORTED?imported_label:kind==BOOT_OWNED?owned_boot_label:NULL;
    return format&&crypt_record((uint8_t*)e,e->ciphertext,c,sizeof(*c),format,domain,seal);
}
static int boot_open(envelope_t *e,size_t size,credentials_t *c){
    lh_wipe(c,sizeof(*c));
    if(size==sizeof(*e)){
        int kind=!memcmp(e->magic,imported_magic,4)?BOOT_IMPORTED:
            !memcmp(e->magic,owned_boot_magic,4)?BOOT_OWNED:-1;
        if(kind>0&&boot_crypt(e,c,kind,false))return kind;
    }else if(size==LEGACY_ENVELOPE_SIZE){
        const uint8_t *format=NULL;const char *domain=NULL;
        if(!memcmp(e->magic,legacy_magic,4)){format=legacy_magic;domain=legacy_label;}
        else if(!memcmp(e->magic,imported_v2_magic,4)){format=imported_v2_magic;domain=imported_v2_label;}
        else if(!memcmp(e->magic,owned_boot_v2_magic,4)){format=owned_boot_v2_magic;domain=owned_boot_v2_label;}
        if(format&&crypt_record((uint8_t*)e,e->ciphertext,c,LEGACY_CREDENTIAL_SIZE,format,domain,false))
            return BOOT_LEGACY;
    }
    lh_wipe(c,sizeof(*c));return -1;
}
// LHF1 was the initial issuer-only format; it could never assign peer IDs.
typedef struct {lh_matter_request_t matter;uint8_t issuer[32];} owned_v1_t;
typedef struct {lh_matter_request_t matter;uint8_t issuer[32];lh_peer_ledger_t peers;} owned_t;
typedef struct {uint8_t header[32],ciphertext[sizeof(owned_t)];} owned_envelope_t;
_Static_assert(sizeof(owned_v1_t)==1368 && offsetof(owned_t,peers)==sizeof(owned_v1_t) &&
               sizeof(owned_t)==2400 && sizeof(owned_envelope_t)==2432,"LHF2 fabric format");
static const uint8_t owned_magic[4]={'L','H','F','2'};
static const char owned_label[]="LightHome ESP32-C5 fabric issuer AES-256-GCM v2";
static const uint8_t owned_v1_magic[4]={'L','H','F','1'};
static const char owned_v1_label[]="LightHome ESP32-C5 fabric issuer AES-256-GCM v1";
#define OWNED_KEY "issuer"
static bool owned_crypt(owned_envelope_t *e,owned_t *p,bool seal){
    return crypt_record(e->header,e->ciphertext,p,sizeof(*p),owned_magic,owned_label,seal);
}
static int owned_load(owned_t *out){
    lh_wipe(out,sizeof(*out));
    hmac_key_id_t id;
    if(!storage_ready||!protected_key(&id))return -1;
    nvs_handle_t h;
    esp_err_t err=nvs_open_from_partition(PART,NS,NVS_READONLY,&h);
    if(err==ESP_ERR_NVS_NOT_FOUND)return 0;
    if(err!=ESP_OK)return -1;
    owned_envelope_t *e=calloc(1,sizeof(*e));size_t size=sizeof(*e);
    int status=-1;
    if(e){
        err=nvs_get_blob(h,OWNED_KEY,e,&size);
        if(err==ESP_ERR_NVS_NOT_FOUND)status=0;
        else if(err==ESP_OK){
            bool ok=false;
            if(size==sizeof(*e))ok=owned_crypt(e,out,false);
            else if(size==32+sizeof(owned_v1_t))
                ok=crypt_record(e->header,e->ciphertext,out,sizeof(owned_v1_t),owned_v1_magic,owned_v1_label,false);
            if(ok&&lh_peer_ledger_valid(&out->peers,out->matter.local_node))status=1;
            else lh_wipe(out,sizeof(*out));
        }
        lh_wipe(e,sizeof(*e));free(e);
    }
    nvs_close(h);return status;
}
static bool owned_save(owned_t *p){
    if(!storage_ready||!lh_peer_ledger_valid(&p->peers,p->matter.local_node))return false;
    owned_envelope_t *e=calloc(1,sizeof(*e));
    bool ok=false;
    if(e&&owned_crypt(e,p,true)){
        nvs_handle_t h;
        if(nvs_open_from_partition(PART,NS,NVS_READWRITE,&h)==ESP_OK){
            esp_err_t err=nvs_set_blob(h,OWNED_KEY,e,sizeof(*e));
            if(err==ESP_OK)err=nvs_commit(h);
            ok=err==ESP_OK;nvs_close(h);
        }
    }
    if(e){lh_wipe(e,sizeof(*e));free(e);}
    return ok;
}
static bool same_owned(const owned_t *p,uint64_t local,const uint8_t *root,size_t len){
    return root&&len>0&&len<=LH_CERT_MAX&&len==p->matter.root_len&&
        local==p->matter.local_node&&!memcmp(root,p->matter.root,len);
}
bool lh_vault_public_peers(uint64_t *local,lh_peer_ledger_t *ledger){
    owned_t *p=calloc(1,sizeof(*p));
    if(!p)return false;
    bool ok=owned_load(p)==1;
    if(ok){
        *local=p->matter.local_node;
        *ledger=p->peers;
    }
    lh_wipe(p,sizeof(*p));free(p);
    return ok;
}
bool lh_vault_peer_confirmed(uint64_t node){
    owned_t *p=calloc(1,sizeof(*p));
    if(!p)return false;
    lh_peer_entry_t entry;
    bool ok=owned_load(p)==1&&lh_peer_ledger_lookup(&p->peers,p->matter.local_node,node,&entry)&&
        entry.state==LH_PEER_CONFIRMED;
    lh_wipe(p,sizeof(*p));free(p);
    return ok;
}
bool lh_vault_mobile_pair(const lh_matter_mobile_request_t *request){
    if(!lh_wifi_ready()||lh_matter_route_busy())return false;
    owned_t *p=calloc(1,sizeof(*p));
    if(!p)return false;
    bool queued=false;
    if(owned_load(p)==1){
        lh_peer_entry_t entry;
        bool allowed=request->node
            ?lh_peer_ledger_lookup(&p->peers,p->matter.local_node,request->node,&entry)&&
                entry.state==(request->mode==PAIR_INSPECT?LH_PEER_CONFIRMED:LH_PEER_COMPLETION_PENDING)
            :p->peers.count<LH_PEER_CAP;
        if(allowed){
            p->matter.scope=lh_wifi_scope();
            queued=lh_matter_pair_mobile(&p->matter,p->issuer,request);
        }
    }
    lh_wipe(p,sizeof(*p));free(p);
    return queued;
}
uint64_t lh_vault_peer_reserve(uint64_t local,const uint8_t *root,size_t len,uint16_t vid,uint16_t pid){
    owned_t *p=calloc(1,sizeof(*p));if(!p)return 0;
    uint64_t node=0;
    if(lh_wifi_ready()&&owned_load(p)==1&&same_owned(p,local,root,len)){
        node=lh_peer_ledger_reserve(&p->peers,local,vid,pid);
        if(node&&!owned_save(p))node=0;
    }
    lh_wipe(p,sizeof(*p));free(p);return node;
}
bool lh_vault_peer_lookup(uint64_t local,const uint8_t *root,size_t len,uint64_t node,lh_peer_entry_t *out){
    if(!out)return false;
    memset(out,0,sizeof(*out));
    owned_t *p=calloc(1,sizeof(*p));if(!p)return false;
    bool ok=owned_load(p)==1&&same_owned(p,local,root,len)&&
        lh_peer_ledger_lookup(&p->peers,local,node,out);
    lh_wipe(p,sizeof(*p));free(p);return ok;
}
bool lh_vault_peer_transition(uint64_t local,const uint8_t *root,size_t len,uint64_t node,uint8_t next){
    owned_t *p=calloc(1,sizeof(*p));if(!p)return false;
    bool ok=lh_wifi_ready()&&owned_load(p)==1&&same_owned(p,local,root,len)&&
        lh_peer_ledger_transition(&p->peers,local,node,next)&&owned_save(p);
    lh_wipe(p,sizeof(*p));free(p);return ok;
}
// 0 empty, authenticated boot kind (>0), -1 unavailable/corrupt/authentication failure.
static int load_key(const char *key,credentials_t *out) {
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
        err=nvs_get_blob(h,key,e,&size);
        if(err==ESP_ERR_NVS_NOT_FOUND)status=0;
        else if(err==ESP_OK)status=boot_open(e,size,out);
        lh_wipe(e,sizeof(*e));free(e);
    }
    nvs_close(h);return status;
}
static int load(credentials_t *out){return load_key(KEY,out);}
static bool save_envelope(const char *key,const envelope_t *record){
    nvs_handle_t h;
    if(nvs_open_from_partition(PART,NS,NVS_READWRITE,&h)!=ESP_OK)return false;
    bool ok=nvs_set_blob(h,key,record,sizeof(*record))==ESP_OK && nvs_commit(h)==ESP_OK;
    nvs_close(h);
    return ok;
}
static bool same_controller(const owned_t *owned,const lh_matter_request_t *r){
    const lh_matter_request_t *p=&owned->matter;
    return same_owned(owned,r->local_node,r->root,r->root_len)&&
        p->vendor==r->vendor&&p->noc_len==r->noc_len&&p->icac_len==r->icac_len&&
        !memcmp(p->noc,r->noc,LH_CERT_MAX)&&!memcmp(p->icac,r->icac,LH_CERT_MAX)&&
        !memcmp(p->key,r->key,sizeof(p->key))&&!memcmp(p->ipk,r->ipk,sizeof(p->ipk));
}
bool lh_vault_mobile_registration_allowed(void){
    credentials_t *saved=calloc(1,sizeof(*saved));
    owned_t *owned=calloc(1,sizeof(*owned));
    uint8_t *config=malloc(LH_CONFIG_MAX);
    bool allowed=false;
    if(saved&&owned&&config&&owned_load(owned)==1){
        const int kind=load(saved);
        if(kind==0||(kind==BOOT_OWNED&&same_controller(owned,&saved->matter))){
            uint64_t revision;
            const int len=lh_config_load(config,LH_CONFIG_MAX,&revision);
            allowed=len==0||(len>0&&lh_config_owned_peers_valid(config,len,
                owned->matter.local_node,&owned->peers));
        }
    }
    if(saved){lh_wipe(saved,sizeof(*saved));free(saved);}
    if(owned){lh_wipe(owned,sizeof(*owned));free(owned);}
    free(config);
    return allowed;
}
static bool validate_topology(credentials_t *c,bool *zigbee,int kind,bool bind,
                              const uint8_t *data,size_t len,uint64_t rev) {
    if(kind!=BOOT_OWNED&&kind!=BOOT_IMPORTED)return false; // legacy needs explicit reauthorization
    bool ok=len>0 && rev==c->revision && c->matter.target_node==rev && c->matter.action==9 &&
            lh_config_boot_valid(data,len,c->matter.local_node,zigbee);
    // Position 3 adds only an observation lane to the explicit resume policy.
    if(ok && c->matter.target_position==3)
        ok=kind==BOOT_IMPORTED && c->matter.target_profile==1 &&
            lh_config_passive_valid(data,len,c->matter.local_node,c->matter.peer_node);
    // Owned boots must authenticate the exact issuer/controller and confirmed
    // ledger. Missing/corrupt data can never downgrade to imported mode.
    // Imported boots require an independent identity, not a way around the
    // owned ledger. Only the pre-prompt validation has an empty root.
    if(ok&&(kind==BOOT_OWNED||c->matter.root_len)){
        owned_t *owned=calloc(1,sizeof(*owned));
        if(!owned)ok=false;
        else{
            int state=owned_load(owned);
            if(kind==BOOT_OWNED)
                ok=state==1&&same_controller(owned,&c->matter)&&
                    lh_config_owned_peers_valid(data,len,c->matter.local_node,&owned->peers);
            else ok=state>=0&&(state==0||!same_owned(owned,c->matter.local_node,c->matter.root,c->matter.root_len));
            lh_wipe(owned,sizeof(*owned));free(owned);
        }
    }
    // A validated, byte-exact topology digest is sealed inside the boot
    // envelope. Only explicit plan/rebind may capture a new one; boot and
    // apply must match even if an altered NVS record claims the same revision.
    uint8_t hash[32];
    if(ok){
        ok=lh_plan_digest(data,(size_t)len,hash);
        if(ok&&bind)memcpy(c->topology_hash,hash,sizeof(hash));
        else if(ok)ok=!memcmp(c->topology_hash,hash,sizeof(hash));
    }
    if(ok && (c->matter.target_position==1 || c->matter.target_position==3))*zigbee=true; // explicit resume only
    return ok;
}
static bool topology(credentials_t *c,bool *zigbee,int kind,bool bind) {
    uint8_t *data=malloc(LH_CONFIG_MAX);if(!data)return false;
    uint64_t rev=0;int len=lh_config_load(data,LH_CONFIG_MAX,&rev);
    bool ok=len>0 && validate_topology(c,zigbee,kind,bind,data,(size_t)len,rev);
    free(data);return ok;
}

// Only advance an armed boot, never invent a new identity, change its policy,
// promote a passive observer, or bind an unreviewed local configuration.
bool lh_vault_prepare_remote(uint64_t base,const uint8_t *json,size_t len,bool persist){
    if(!base || base==UINT64_MAX || !json || !len || len>LH_CONFIG_MAX ||
       atomic_flag_test_and_set(&boot_writer))return false;
    credentials_t *c=calloc(1,sizeof(*c));
    int kind=c?load(c):-1;
    bool zigbee=false;
    bool ok=kind>0 && c->revision==base && c->matter.target_position!=3 &&
        topology(c,&zigbee,kind,false);
    if(ok){
        c->revision=c->matter.target_node=base+1;
        ok=validate_topology(c,&zigbee,kind,true,json,len,base+1);
    }
    if(ok && persist){
        envelope_t *e=calloc(1,sizeof(*e));
        credentials_t *check=calloc(1,sizeof(*check));
        ok=e && check && boot_crypt(e,c,kind,true) && save_envelope(NEXT_KEY,e) &&
            load_key(NEXT_KEY,check)==kind && !memcmp(check,c,sizeof(*c));
        if(e){lh_wipe(e,sizeof(*e));free(e);}
        if(check){lh_wipe(check,sizeof(*check));free(check);}
    }
    if(c){lh_wipe(c,sizeof(*c));free(c);}
    atomic_flag_clear(&boot_writer);
    return ok;
}

// Recovery runs before Wi-Fi, so copy the already authenticated envelope
// without asking for entropy. Require a still-present predecessor, the same
// identity and policy, and a byte-exact match to the now durable topology.
static bool finish_remote(uint64_t revision){
    if(!revision || atomic_flag_test_and_set(&boot_writer))return false;
    credentials_t *c=calloc(1,sizeof(*c)),*next=calloc(1,sizeof(*next));
    envelope_t *e=calloc(1,sizeof(*e));
    int kind=c?load(c):-1;
    bool zigbee=false;
    bool ok=false;
    if(kind!=BOOT_IMPORTED && kind!=BOOT_OWNED)goto done;
    if(c->revision==revision){ok=topology(c,&zigbee,kind,false);goto done;}
    if(!e || !next || !c->revision || c->revision!=revision-1 || c->matter.target_position==3)goto done;
    nvs_handle_t h;
    if(nvs_open_from_partition(PART,NS,NVS_READONLY,&h)!=ESP_OK)goto done;
    size_t size=sizeof(*e);
    esp_err_t err=nvs_get_blob(h,NEXT_KEY,e,&size);
    nvs_close(h);
    if(err!=ESP_OK || size!=sizeof(*e) || boot_open(e,size,next)!=kind)goto done;
    c->revision=c->matter.target_node=revision;
    memcpy(c->topology_hash,next->topology_hash,sizeof(c->topology_hash));
    ok=!memcmp(c,next,sizeof(*c)) && topology(next,&zigbee,kind,false) &&
        save_envelope(KEY,e) && load(c)==kind && !memcmp(c,next,sizeof(*c));
done:
    if(e){lh_wipe(e,sizeof(*e));free(e);}
    if(c){lh_wipe(c,sizeof(*c));free(c);}
    if(next){lh_wipe(next,sizeof(*next));free(next);}
    atomic_flag_clear(&boot_writer);
    return ok;
}
bool lh_remote_rebind(uint64_t revision){
    if(!lh_matter_maintenance_begin())return false;
    bool ok=finish_remote(revision);
    lh_matter_maintenance_end();
    return ok;
}
static bool decimal(const char *s,uint64_t max,uint64_t *out){
    if(!*s)return false;
    for(const char *p=s;*p;p++)if(*p<'0'||*p>'9')return false;
    errno=0;char *end;unsigned long long n=strtoull(s,&end,10);
    if(errno||*end||!n||n>max)return false;
    *out=n;return true;
}
// A generated TRADFRI identity outlives individual lamp mappings. Only the
// provisioning transaction is bound to the reviewed topology and revision.
#define GATEWAY_KEY "gateway_v1"
static const uint8_t gateway_magic[4]={'L','H','G','1'};
static const char gateway_label[]="LightHome/TRADFRI/gateway/v1";
typedef struct {
    uint8_t header[32], ciphertext[sizeof(lh_gateway_credentials_t)];
} gateway_envelope_t;
_Static_assert(sizeof(gateway_envelope_t)==242,"Gateway v1 envelope layout");
static struct {
    uint64_t revision;
    uint8_t topology[32];
    gateway_envelope_t record;
} gateway_candidate;
static int64_t gateway_at;

static bool gateway_ip(const char *text){
    struct in_addr addr;
    if(inet_pton(AF_INET,text,&addr)!=1)return false;
    uint32_t first=ntohl(addr.s_addr)>>24;
    return first>0 && first!=127 && first<224;
}
static bool gateway_field(const char *text,size_t cap){
    const char *end=memchr(text,0,cap);
    if(!end||end==text)return false;
    for(;text<end;text++)if(*text<'!'||*text>'~')return false;
    return true;
}
static bool gateway_valid(const lh_gateway_credentials_t *g){
    return gateway_field(g->ip,sizeof(g->ip)) && gateway_ip(g->ip) &&
        gateway_field(g->identity,sizeof(g->identity)) && gateway_field(g->psk,sizeof(g->psk));
}
// Missing, authentic and unreadable records are distinct. Even corrupt
// records prevent replacement by the provisioning console.
static int gateway_read(lh_gateway_credentials_t *out){
    lh_wipe(out,sizeof(*out));
    hmac_key_id_t id;
    if(!storage_ready||!protected_key(&id))return -1;
    nvs_handle_t h;
    esp_err_t err=nvs_open_from_partition(PART,NS,NVS_READONLY,&h);
    if(err==ESP_ERR_NVS_NOT_FOUND)return 0;
    if(err!=ESP_OK)return -1;
    gateway_envelope_t record;
    size_t n=sizeof(record);
    err=nvs_get_blob(h,GATEWAY_KEY,&record,&n);
    nvs_close(h);
    bool ok=err==ESP_OK && n==sizeof(record) &&
        crypt_record(record.header,record.ciphertext,out,sizeof(*out),gateway_magic,gateway_label,false) &&
        gateway_valid(out);
    lh_wipe(&record,sizeof(record));
    if(!ok)lh_wipe(out,sizeof(*out));
    return ok?1:err==ESP_ERR_NVS_NOT_FOUND?0:-1;
}
bool lh_gateway_load(lh_gateway_credentials_t *out){
    return out && gateway_read(out)==1;
}
static bool gateway_topology(uint64_t revision,uint8_t hash[32]){
    uint8_t *data=malloc(LH_CONFIG_MAX);
    if(!data)return false;
    uint64_t actual=0;
    int len=lh_config_load(data,LH_CONFIG_MAX,&actual);
    bool ok=len>0 && revision==actual && lh_plan_digest(data,(size_t)len,hash);
    free(data);
    return ok;
}
static void gateway_discard(void){
    lh_wipe(&gateway_candidate,sizeof(gateway_candidate));
    gateway_at=0;
}
static int gateway_plan(int argc,char **argv){
    gateway_discard();
    lh_gateway_credentials_t g={0};
    uint64_t rev;
    char digest[65];
    gateway_envelope_t *record=&gateway_candidate.record;
    bool ok=argc==3 && decimal(argv[1],UINT64_MAX,&rev) && strlen(argv[2])<sizeof(g.ip) &&
        gateway_ip(argv[2]) && lh_wifi_ready() && gateway_read(&g)==0 &&
        gateway_topology(rev,gateway_candidate.topology);
    if(ok){
        gateway_candidate.revision=rev;
        strcpy(g.ip,argv[2]);
        ok=lh_hidden_input("Gateway identity",g.identity,sizeof(g.identity)) &&
            lh_hidden_input("Gateway PSK",g.psk,sizeof(g.psk)) && gateway_valid(&g) &&
            crypt_record(record->header,record->ciphertext,&g,sizeof(g),gateway_magic,gateway_label,true) &&
            plan_hex(&gateway_candidate,sizeof(gateway_candidate),digest);
    }
    lh_wipe(&g,sizeof(g));
    if(!ok){gateway_discard();puts("Gateway plan refused.");return 1;}
    gateway_at=esp_timer_get_time();
    printf("gateway plan revision=%" PRIu64 " ip=%s plan_id=%s\n",rev,argv[2],digest);
    return 0;
}
static int gateway_apply(int argc,char **argv){
    uint64_t rev;
    uint8_t topology[32];
    char digest[65];
    int64_t now=esp_timer_get_time();
    lh_gateway_credentials_t check;
    gateway_envelope_t *record=&gateway_candidate.record;
    bool ok=argc==3 && decimal(argv[1],UINT64_MAX,&rev) && rev==gateway_candidate.revision &&
        now>=gateway_at && now-gateway_at<PLAN_TTL_US &&
        plan_hex(&gateway_candidate,sizeof(gateway_candidate),digest) && !strcmp(digest,argv[2]) &&
        gateway_topology(rev,topology) && !memcmp(topology,gateway_candidate.topology,sizeof(topology)) &&
        gateway_read(&check)==0;
    nvs_handle_t h;
    if(ok)ok=nvs_open_from_partition(PART,NS,NVS_READWRITE,&h)==ESP_OK;
    if(ok){
        ok=nvs_set_blob(h,GATEWAY_KEY,record,sizeof(*record))==ESP_OK && nvs_commit(h)==ESP_OK;
        nvs_close(h);
        if(ok)ok=lh_gateway_load(&check);
    }
    lh_wipe(&check,sizeof(check));
    gateway_discard();
    printf("gateway_saved=%d\n",ok);
    return !ok;
}
static int gateway_status(int argc,char **argv){
    (void)argv;
    if(argc!=1)return 1;
    lh_gateway_credentials_t g;
    int state=gateway_read(&g);
    lh_wipe(&g,sizeof(g));
    printf("gateway_record=%d\n",state);
    return state<0;
}

// Explicit one-time bootstrap: never replace an existing issuer, even if
// it is corrupt. No network commissioning, no changes to boot authorization.
static int fabric_create(int argc,char **argv){
    uint64_t vendor;
    if(argc!=2||!decimal(argv[1],65535,&vendor)||!lh_wifi_ready()||lh_matter_route_busy())return 1;
    owned_t *p=calloc(1,sizeof(*p));
    bool ok=false;
    if(p&&owned_load(p)==0){
        p->matter.vendor=vendor;
        ok=lh_matter_owned_fabric(&p->matter,p->issuer,true)&&owned_save(p);
    }
    if(ok)printf("Board-owned fabric created; local_node=%" PRIu64 " (not commissioned or activated)\n",p->matter.local_node);
    else puts("Fabric creation refused or failed; no replacement attempted. Inspect fabric-status.");
    if(p){lh_wipe(p,sizeof(*p));free(p);}
    return !ok;
}
// Test the real issuer path without installing a new issuer or opening
// a commissioning window. An existing record must pass on its own merits.
static int fabric_check(int argc,char **argv){
    (void)argv;
    if(argc!=1||lh_matter_route_busy()||!lh_wifi_ready())return 1;
    owned_t *p=calloc(1,sizeof(*p));
    int state=p?owned_load(p):-1;
    bool ok=false;
    if(state==0){
        p->matter.vendor=65521; // transient Matter test vendor
        owned_envelope_t *envelope=calloc(1,sizeof(*envelope));
        if(envelope){
            ok=lh_matter_owned_fabric(&p->matter,p->issuer,true)&&owned_crypt(envelope,p,true);
            lh_wipe(p,sizeof(*p));
            ok=ok&&owned_crypt(envelope,p,false)&&lh_peer_ledger_valid(&p->peers,p->matter.local_node);
            lh_wipe(envelope,sizeof(*envelope));free(envelope);
        }
    }else if(state==1)ok=true;
    if(ok)ok=lh_matter_owned_fabric(&p->matter,p->issuer,false);
    if(p){lh_wipe(p,sizeof(*p));free(p);}
    printf("issuer_check=%s source=%s persisted=0\n",ok?"passed":"failed",
           state==1?"stored":state==0?"temporary":"unavailable");
    return !ok;
}
static int fabric_status(int argc,char **argv){
    (void)argv;if(argc!=1)return 1;
    owned_t *p=calloc(1,sizeof(*p));if(!p)return 1;
    int state=owned_load(p);
    printf("owned_fabric_record=%d",state);
    if(state==1){
        unsigned reserved=0,pending=0,confirmed=0;
        for(unsigned i=0;i<p->peers.count;i++){
            switch(p->peers.entries[i].state){
                case LH_PEER_RESERVED:reserved++;break;
                case LH_PEER_COMPLETION_PENDING:pending++;break;
                case LH_PEER_CONFIRMED:confirmed++;break;
            }
        }
        printf(" local_node=%" PRIu64 " vendor=%u reserved=%u completion_pending=%u confirmed=%u",
               p->matter.local_node,p->matter.vendor,reserved,pending,confirmed);
    }
#if CONFIG_LIGHTHOME_EXPERIMENTAL_MATTER_BLE
    puts(" commissioning=experimental_on_network_ble_verified_crl");
#else
    puts(" commissioning=experimental_on_network_verified_crl");
#endif
    lh_wipe(p,sizeof(*p));free(p);return state<0;
}
static int fabric_pair(int argc,char **argv){
    bool inspect=argc>0&&!strcmp(argv[0],"fabric-inspect");
    bool recover=argc>0&&!strcmp(argv[0],"fabric-reconcile");uint64_t peer=0;uint8_t mode=inspect?3:0;
    bool ble=argc>0&&!strcmp(argv[0],"fabric-pair-ble");
    if(ble){
#if CONFIG_LIGHTHOME_EXPERIMENTAL_MATTER_BLE
        if(argc!=2)return 1;
        if(!strcmp(argv[1],"wifi"))mode=1;
        else if(!strcmp(argv[1],"thread"))mode=2;
        else return 1;
#else
        return 1;
#endif
    }
    if(((recover||inspect)?(argc!=2||!decimal(argv[1],0xffffffefffffffffULL,&peer)):(!ble&&argc!=1))||
       !lh_wifi_ready()||lh_matter_route_busy())return 1;
    owned_t *p=calloc(1,sizeof(*p));bool queued=false;
    if(p&&owned_load(p)==1){
        lh_peer_entry_t entry={0};
        if(!recover&&!inspect&&p->peers.count>=LH_PEER_CAP)
            puts("Owned peer reservation ledger is full; no new setup code accepted.");
        else if((!recover&&!inspect)||(lh_peer_ledger_lookup(&p->peers,p->matter.local_node,peer,&entry)&&entry.state==(inspect?LH_PEER_CONFIRMED:LH_PEER_COMPLETION_PENDING)))
            queued=lh_matter_pair(&p->matter,p->issuer,peer,mode);
    }
    if(p){lh_wipe(p,sizeof(*p));free(p);}
    if(queued)puts("Matter operation queued; use fabric-operation-status to check result. No topology change.");
    else puts("Pairing/reconciliation refused; inspect fabric-peers. No topology change.");
    return !queued;
}
static int fabric_peers(int argc,char **argv){
    (void)argv;if(argc!=1)return 1;
    owned_t *p=calloc(1,sizeof(*p));if(!p)return 1;
    int state=owned_load(p);
    if(state==1){
        printf("owned local_node=%" PRIu64 " reservations=%" PRIu64 "/%u\n",
               p->matter.local_node,p->peers.count,LH_PEER_CAP);
        for(unsigned i=0;i<p->peers.count;i++){
            const lh_peer_entry_t *e=&p->peers.entries[i];
            const char *status=e->state==LH_PEER_CONFIRMED?"confirmed":
                e->state==LH_PEER_COMPLETION_PENDING?"completion_pending":"reserved";
            printf("peer=%" PRIu64 " vendor=%u product=%u status=%s\n",
                   e->node,e->vid,e->pid,status);
        }
    }else puts("No authenticated owned fabric record.");
    lh_wipe(p,sizeof(*p));free(p);return state!=1;
}
static int plan(int argc,char **argv){
    discard();
    hmac_key_id_t id;
    if(argc!=4||!storage_ready||!protected_key(&id)||lh_matter_route_busy()||!lh_wifi_ready()){
        puts("Boot plan needs protected vault, active lab Wi-Fi and stopped controller.");
        return 1;
    }
    credentials_t *plain=calloc(1,sizeof(*plain));if(!plain)return 1;
    // Do not turn a saved owned boot into an imported one, even if the
    // issuer has disappeared. Switching modes requires explicit boot-disable.
    int previous=load(plain);
    lh_wipe(plain,sizeof(*plain));
    if(previous<0||previous==BOOT_OWNED){free(plain);puts("Imported boot plan refused; existing boot record preserved.");return 1;}
    candidate=calloc(1,sizeof(*candidate));if(!candidate){free(plain);return 1;}
    uint64_t vendor;bool zigbee=false;
    if(!decimal(argv[1],UINT64_MAX,&plain->revision)||
       !decimal(argv[2],0xffffffefffffffffULL,&plain->matter.local_node)||
       !decimal(argv[3],65535,&vendor))goto fail;
    plain->matter.target_node=plain->revision;plain->matter.action=9;
    plain->matter.vendor=vendor;
    if(!topology(plain,&zigbee,BOOT_IMPORTED,true) || !lh_wifi_capture(&plain->wifi) ||
       !lh_matter_prompt_identity(&plain->matter) ||
       !lh_matter_validate_identity(&plain->matter) || !topology(plain,&zigbee,BOOT_IMPORTED,false) || !boot_crypt(candidate,plain,BOOT_IMPORTED,true))goto fail;
    uint64_t revision=plain->revision;
    lh_wipe(plain,sizeof(*plain));free(plain); // only ciphertext staged
    return publish_plan(revision,zigbee,"credentials=validated");
fail:
    lh_wipe(plain,sizeof(*plain));free(plain);
    discard();puts("Boot plan rejected; stored credentials unchanged.");return 1;
}
// Once an owned fabric has commissioned peers, it can use the existing
// revision-bound boot flow without exporting either operational private key.
static int plan_owned(int argc,char **argv){
    discard();
    uint64_t expected;
    bool zigbee=false;
    if(argc!=2||!decimal(argv[1],UINT64_MAX,&expected)||!lh_wifi_ready()||lh_matter_route_busy())return 1;
    owned_t *owned=calloc(1,sizeof(*owned));
    credentials_t *plain=calloc(1,sizeof(*plain));
    bool ok=false;
    if(!owned||!plain||owned_load(owned)!=1)goto done;
    // Never implicitly change the boot fabric, even if its topology is stale.
    int previous=load(plain);
    if(previous<0)goto done;
    if(previous>0&&!same_controller(owned,&plain->matter))goto done;
    lh_wipe(plain,sizeof(*plain));
    plain->matter=owned->matter;
    plain->revision=expected;plain->matter.target_node=expected;plain->matter.action=9;
    candidate=calloc(1,sizeof(*candidate));
    ok=candidate&&topology(plain,&zigbee,BOOT_OWNED,true)&&lh_wifi_capture(&plain->wifi)&&
        lh_matter_owned_fabric(&owned->matter,owned->issuer,false)&&boot_crypt(candidate,plain,BOOT_OWNED,true);
done:
    if(owned){lh_wipe(owned,sizeof(*owned));free(owned);}
    if(plain){lh_wipe(plain,sizeof(*plain));free(plain);}
    if(!ok){discard();puts("Owned boot plan refused; existing boot identity preserved.");return 1;}
    return publish_plan(expected,zigbee,"owned_fabric=1");
}
// A changed topology deliberately disarms old boot authorization; reuse the
// same authenticated identity only after an explicit new revision plan.
static int rebind(int argc,char **argv){
    discard();
    uint64_t expected;bool zigbee=false;
    if(argc!=2||!decimal(argv[1],UINT64_MAX,&expected)||lh_matter_route_busy()||!lh_wifi_ready())return 1;
    credentials_t *plain=calloc(1,sizeof(*plain));if(!plain)return 1;
    int kind=load(plain);
    // Legacy records cannot establish their provenance; use explicit
    // boot-plan-owned or boot-plan with the existing imported identity.
    bool ok=kind==BOOT_IMPORTED||kind==BOOT_OWNED;
    if(ok){
        // A listener belongs to the exact original topology, never carry
        // it across a rebind (including promotion to a mapped wheel).
        if(plain->matter.target_position==3){
            plain->matter.target_position=1;plain->matter.peer_node=0;
            puts("Rebind drops passive wheel; review before applying.");
        }
        plain->revision=expected;plain->matter.target_node=expected;
        candidate=calloc(1,sizeof(*candidate));
        ok=candidate&&topology(plain,&zigbee,kind,true)&&boot_crypt(candidate,plain,kind,true);
    }
    lh_wipe(plain,sizeof(*plain));free(plain);
    if(!ok){discard();puts("Cannot rebind stored credentials to requested topology.");return 1;}
    return publish_plan(expected,zigbee,"reuse_authenticated_credentials=1");
}
// A public node number is not a route. The managed receiver never passes
// these reports to the rules queue. Bind it to this exact verified topology.
static int watch_plan(int argc,char **argv){
    discard();
    uint64_t expected,node=0;
    if(argc!=3 || !decimal(argv[1],UINT64_MAX,&expected) ||
       (strcmp(argv[2],"off") && !decimal(argv[2],0xffffffefffffffffULL,&node)) ||
       lh_matter_route_busy() || !lh_wifi_ready())return 1;
    credentials_t *plain=calloc(1,sizeof(*plain));
    if(!plain)return 1;
    bool zigbee=false;
    int kind=load(plain);
    bool ok=kind==BOOT_IMPORTED && plain->revision==expected && plain->matter.target_profile==1 &&
        (plain->matter.target_position==1 || plain->matter.target_position==3) &&
        topology(plain,&zigbee,kind,false);
    if(ok){
        plain->matter.target_position=node?3:1;
        plain->matter.peer_node=node;
        candidate=calloc(1,sizeof(*candidate));
        ok=candidate && topology(plain,&zigbee,kind,false) && boot_crypt(candidate,plain,kind,true);
    }
    lh_wipe(plain,sizeof(*plain));free(plain);
    if(!ok){discard();return 1;}
    char summary[80];
    snprintf(summary,sizeof(summary),"passive_node=%" PRIu64 " wheel_routing=0",node);
    return publish_plan(expected,zigbee,summary);
}
// Change only the protected automation flags. Never adopt a different
// topology or identity, including a same-revision configuration change.
static int behavior_plan(int argc,char **argv){
    discard();
    uint64_t expected;
    bool zigbee=false;
    if(argc!=4 || !decimal(argv[1],UINT64_MAX,&expected) ||
       (strcmp(argv[2],"auto") && strcmp(argv[2],"default")) ||
       (strcmp(argv[3],"resume") && strcmp(argv[3],"topology")) ||
       lh_matter_route_busy() || !lh_wifi_ready())return 1;
    credentials_t *plain=calloc(1,sizeof(*plain));
    if(!plain)return 1;
    int kind=load(plain);
    bool automatic=!strcmp(argv[2],"auto");
    bool resume=!strcmp(argv[3],"resume");
    bool ok=plain->revision==expected && plain->matter.target_position!=3 && topology(plain,&zigbee,kind,false);
    if(ok){
        plain->matter.target_profile=automatic;
        plain->matter.target_position=resume;
        zigbee=false;
        candidate=calloc(1,sizeof(*candidate));
        ok=candidate && topology(plain,&zigbee,kind,false) && boot_crypt(candidate,plain,kind,true);
    }
    lh_wipe(plain,sizeof(*plain));free(plain);
    if(!ok){discard();return 1;}
    return publish_plan(expected,zigbee,automatic?"auto_color=1":"auto_color=0");
}
static int apply_exclusive(int argc,char **argv){
    uint64_t expected;bool zigbee=false;char id[65];
    if(argc!=3||!plan_remaining_us()||!decimal(argv[1],UINT64_MAX,&expected)||expected!=candidate_revision||
       !boot_plan_id(id)||strcmp(argv[2],id)||lh_matter_route_busy()){
        discard();puts("Boot plan stale or unavailable.");return 1;
    }
    credentials_t *plain=calloc(1,sizeof(*plain));
    if(!plain){discard();return 1;}
    int kind=boot_open(candidate,sizeof(*candidate),plain);
    bool valid=kind>0&&plain->revision==expected&&topology(plain,&zigbee,kind,false)&&plan_remaining_us();
    lh_wipe(plain,sizeof(*plain));free(plain);
    if(!valid){discard();puts("Boot plan no longer matches topology.");return 1;}
    bool saved=save_envelope(KEY,candidate);
    discard();
    if(!saved){puts("Encrypted boot apply failed; inspect boot-status.");return 1;}
    puts("Encrypted credentials saved; automatic startup armed for matching revision on next boot.");
    return 0;
}
static int apply(int argc,char **argv){
    if(atomic_flag_test_and_set(&boot_writer))return 1;
    int result=apply_exclusive(argc,argv);
    atomic_flag_clear(&boot_writer);
    return result;
}
static int plan_status(int argc,char **argv){
    (void)argv;if(argc!=1)return 1;
    if(!candidate){puts("boot_plan=none");return 0;}
    int64_t remaining=plan_remaining_us();char id[65];
    if(!remaining||!boot_plan_id(id)){discard();puts("boot_plan=expired; replan");return 0;}
    printf("boot_plan=staged revision=%" PRIu64 " expires_in_seconds=%" PRId64 " plan_id=%s\n",
        candidate_revision,(remaining+999999)/1000000,id);
    return 0;
}
static int cancel(int argc,char **argv){(void)argv;if(argc!=1)return 1;discard();return 0;}
static int disable(int argc,char **argv){
    (void)argv;
    if(argc!=1 || !storage_ready || atomic_flag_test_and_set(&boot_writer))return 1;
    discard();
    nvs_handle_t h;esp_err_t err=nvs_open_from_partition(PART,NS,NVS_READWRITE,&h);
    if(err==ESP_OK){
        err=nvs_erase_key(h,KEY);
        if(err==ESP_ERR_NVS_NOT_FOUND)err=ESP_OK;
        if(err==ESP_OK)err=nvs_erase_key(h,NEXT_KEY);
        if(err==ESP_ERR_NVS_NOT_FOUND)err=ESP_OK;
        if(err==ESP_OK)err=nvs_commit(h);
        nvs_close(h);}
    atomic_flag_clear(&boot_writer);
    puts(err==ESP_OK?"Automatic startup disabled; stored credential record removed. Running tasks unchanged.":"Could not disable boot record.");
    return err!=ESP_OK;
}
static int status(int argc,char **argv){
    (void)argv;if(argc!=1)return 1;
    hmac_key_id_t id;bool key=protected_key(&id);
    credentials_t *c=calloc(1,sizeof(*c));if(!c)return 1;
    int state=load(c);bool zigbee=false;
    bool armed=state>0&&topology(c,&zigbee,state,false);
    printf("vault_available=%d protected_hmac_key=%d flash_encryption=%d secure_boot=%d record=%d armed=%d\n",
           storage_ready,key,esp_flash_encryption_enabled(),esp_secure_boot_enabled(),state>0?1:state,armed);
    if(armed)printf("boot_auto_color=%d zigbee_resume=%d\n",c->matter.target_profile==1,zigbee);
    if(armed)printf("boot_passive_node=%" PRIu64 "\n",c->matter.target_position==3?c->matter.peer_node:(uint64_t)0);
    if(state>0)printf("boot_origin=%s\n",state==BOOT_OWNED?"owned":state==BOOT_IMPORTED?"imported":"legacy_reauthorization_required");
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
        ok=boot_crypt(first,plain,BOOT_IMPORTED,true)&&boot_crypt(second,plain,BOOT_IMPORTED,true)&&
            memcmp(first->nonce,second->nonce,sizeof(first->nonce))!=0&&
            boot_open(first,sizeof(*first),decoded)==BOOT_IMPORTED&&!memcmp(plain,decoded,sizeof(*plain));
        if(ok){first->tag[0]^=1;ok=boot_open(first,sizeof(*first),decoded)<0;}
    }
    if(plain){lh_wipe(plain,sizeof(*plain));free(plain);}
    if(decoded){lh_wipe(decoded,sizeof(*decoded));free(decoded);}
    if(first){lh_wipe(first,sizeof(*first));free(first);}
    if(second){lh_wipe(second,sizeof(*second));free(second);}
    printf("vault-self-test=%s (no persistent writes)\n",ok?"passed":"failed");
    return !ok;
}
// Explicit activation without reboot. The persisted plan must still match
// the requested topology revision and the already-connected lab Wi-Fi.
// This never starts a new Wi-Fi network or forms a new Zigbee network.
static int boot_start(int argc,char **argv){
    bool watch=!strcmp(argv[0],"boot-watch");
    uint64_t expected,node=0;bool zigbee=false,ok=false;
    if(argc!=(watch?3:2)||!decimal(argv[1],UINT64_MAX,&expected)||!lh_wifi_ready()||lh_matter_route_busy())return 1;
    if(watch&&!decimal(argv[2],0xffffffefffffffffULL,&node))return 1;
    credentials_t *c=calloc(1,sizeof(*c));lh_wifi_credentials_t current={0};
    int kind=c?load(c):-1;
    if(kind>0&&(!watch||(kind==BOOT_IMPORTED&&c->matter.target_profile==1&&node!=c->matter.local_node))&&
       c->revision==expected&&topology(c,&zigbee,kind,false)&&lh_wifi_capture(&current)&&
       !memcmp(&current,&c->wifi,sizeof(current))){
        if(zigbee){
            esp_err_t status=lh_zigbee_resume();
            if(status!=ESP_OK&&status!=ESP_ERR_INVALID_STATE)puts("Zigbee resume unavailable; Zigbee lamps remain offline.");
        }
        // This diagnostic is only held in the worker copy. Never add a
        // wheel to the authorized routes, or alter the saved boot record.
        if(watch){c->matter.target_position=3;c->matter.peer_node=node;}
        ok=lh_matter_start_saved(&c->matter);
    }
    lh_wipe(&current,sizeof(current));if(c){lh_wipe(c,sizeof(*c));free(c);}
    puts(ok?"Saved controller starting (matching Wi-Fi and revision).":"Saved controller start refused; inspect boot-status and Wi-Fi.");
    return !ok;
}
// Called before the console starts. Retry transient driver/task allocation
// errors without racing manual commands or changing the authenticated record.
// AP unavailability is not a driver failure; the saved Matter worker handles
// that with its own ongoing reconnect backoff. Each phase gets at most three
// attempts (1 s, then 2 s between them); don't trap the board in boot forever.
#define BOOT_START_ATTEMPTS 3u
static void boot_backoff(unsigned attempt){
    if(attempt+1<BOOT_START_ATTEMPTS)vTaskDelay(pdMS_TO_TICKS(1000u*(1u<<attempt)));
}
void lh_vault_autostart(void){
    credentials_t *c=calloc(1,sizeof(*c));if(!c)return;
    bool zigbee=false;
    int kind=load(c);
    bool armed=kind>0 && topology(c,&zigbee,kind,false);
    if(!armed && (kind==BOOT_IMPORTED || kind==BOOT_OWNED) && c->revision<UINT64_MAX &&
       finish_remote(c->revision+1)){
        kind=load(c);
        armed=kind>0 && topology(c,&zigbee,kind,false);
    }
    if(!armed){
        lh_wifi_lab_autostart();
        goto done;
    }
    bool wifi=false;
    for(unsigned attempt=0;attempt<BOOT_START_ATTEMPTS;attempt++){
        if(lh_wifi_start_saved(&c->wifi)){wifi=true;break;}
        boot_backoff(attempt);
    }
    if(!wifi){puts("Auto startup: Wi-Fi driver initialization failed after retries; not starting controller.");goto done;}
    if(zigbee){
        bool resumed=false;
        for(unsigned attempt=0;attempt<BOOT_START_ATTEMPTS;attempt++){
            if(lh_zigbee_resume()==ESP_OK){resumed=true;break;}
            boot_backoff(attempt);
        }
        if(!resumed)puts("Auto startup: Zigbee resume unavailable after retries; Zigbee lamps remain offline.");
    }
    bool controller=false;
    for(unsigned attempt=0;attempt<BOOT_START_ATTEMPTS;attempt++){
        if(lh_matter_start_saved(&c->matter)){controller=true;break;}
        boot_backoff(attempt);
    }
    puts(controller?"Auto startup: connecting to saved topology.":"Auto startup: controller task allocation failed after retries.");
done:
    lh_wipe(c,sizeof(*c));free(c);
}

// Fail closed even when a protected vault is unreadable or has multiple keys.
// Never fall back to plaintext on a provisioned controller.
bool lh_vault_allows_lab_observer(void) {
    if(!storage_ready || esp_secure_boot_enabled() || esp_flash_encryption_enabled())return false;
    for(int block=EFUSE_BLK_KEY0;block<EFUSE_BLK_KEY_MAX;block++)
        if(esp_efuse_get_key_purpose((esp_efuse_block_t)block)==ESP_EFUSE_KEY_PURPOSE_HMAC_UP)return false;
    nvs_handle_t h;
    esp_err_t err=nvs_open_from_partition(PART,NS,NVS_READONLY,&h);
    if(err==ESP_ERR_NVS_NOT_FOUND)return true;
    if(err!=ESP_OK)return false;
    const char *keys[]={KEY,OWNED_KEY,BRIDGE_KEY,GATEWAY_KEY,PROBE_KEY,ACCESSORY_KEY,HOMEKIT_KEY,
                        phone_slot.key,phone_time.key,phone_revoked.key,power_slot.key};
    bool empty=true;
    for(size_t i=0;i<sizeof(keys)/sizeof(*keys);i++){
        size_t n=0;
        if(nvs_get_blob(h,keys[i],NULL,&n)!=ESP_ERR_NVS_NOT_FOUND){empty=false;break;}
    }
    nvs_close(h);
    return empty;
}

void lh_vault_register_console(void){
    storage_ready=nvs_flash_init_partition(PART)==ESP_OK;
    const esp_console_cmd_t cmds[]={
        {.command="admin-provision",.help="Enroll a new encrypted management PSK via USB only",.func=provision_admin},
        {.command="gateway-plan",.help="Stage generated TRADFRI access REV IPv4 via hidden prompts",.func=gateway_plan},
        {.command="gateway-apply",.help="Save new encrypted TRADFRI access REV PLAN_ID",.func=gateway_apply},
        {.command="gateway-status",.help="Inspect TRADFRI record without secrets",.func=gateway_status},
        {.command="vault-self-test",.help="Test hardware HMAC/AES-GCM with synthetic data; no persistent writes",.func=self_test},
        {.command="fabric-check",.help="Check saved issuer or generate a temporary one in RAM only",.func=fabric_check},
        {.command="fabric-create",.help="Create independent board-owned fabric VENDOR once (no pairing or activation)",.func=fabric_create},
        {.command="fabric-status",.help="Inspect owned fabric (no secrets)",.func=fabric_status},
        {.command="fabric-pair",.help="Experimental on-network pairing with hidden code and verified trust (controller stopped)",.func=fabric_pair},
        #if CONFIG_LIGHTHOME_EXPERIMENTAL_MATTER_BLE
        {.command="fabric-pair-ble",.help="Experimental factory-new pairing: wifi|thread (all credentials hidden)",.func=fabric_pair},
#endif
        {.command="fabric-inspect",.help="Read confirmed public NODE endpoint capabilities; no device writes (controller stopped)",.func=fabric_pair},
        {.command="fabric-reconcile",.help="Recover a pending public NODE using existing CASE identity (controller stopped)",.func=fabric_pair},
        {.command="fabric-peers",.help="List public peer IDs and pairing status (no secrets)",.func=fabric_peers},
        {.command="boot-status",.help="Inspect encrypted boot vault and revision match (no secrets)",.func=status},
        {.command="boot-plan",.help="Stage current lab Wi-Fi and hidden fabric credentials REV NODE VENDOR",.func=plan},
        {.command="boot-plan-owned",.help="Stage board-owned controller for topology REV (never replace another boot fabric)",.func=plan_owned},
        {.command="boot-rebind-plan",.help="Stage existing encrypted identity for new topology REV",.func=rebind},
        {.command="boot-plan-status",.help="Inspect staged boot revision, plan ID and remaining lifetime",.func=plan_status},
        {.command="boot-behavior-plan",.help="Stage protected policy REV auto|default resume|topology",.func=behavior_plan},
        {.command="boot-apply",.help="Commit: boot-apply REVISION PLAN_ID; arm next boot",.func=apply},
        {.command="boot-watch-plan",.help="Stage passive wheel on imported auto/resume boot REV NODE|off",.func=watch_plan},
        {.command="boot-watch",.help="Start imported auto controller with one passive wheel REV NODE until stop",.func=boot_start},
        {.command="boot-start",.help="Start saved controller explicitly for REV on matching active Wi-Fi (no reboot)",.func=boot_start},
        {.command="boot-cancel",.help="Wipe staged credential plan",.func=cancel},
        {.command="boot-disable",.help="Remove persisted boot credential record, leave topology and active tasks",.func=disable},
    };
    for(unsigned i=0;i<sizeof(cmds)/sizeof(cmds[0]);i++)ESP_ERROR_CHECK(esp_console_cmd_register(&cmds[i]));
}

bool lh_remote_resume(uint64_t revision){
    char rev[24];
    snprintf(rev,sizeof(rev),"%" PRIu64,revision);
    char *args[]={"boot-start",rev};
    return revision && !boot_start(2,args);
}

static const bridge_slot_t pending_slot={"hub_pending",{'L','H','P','2'},"LightHome/hub/pending/v2"};
static const bridge_slot_t claim_slot={"hub_claim",{'L','H','C','1'},"LightHome/hub/claimed/v1"};
bool lh_claim_unused(void){
    hmac_key_id_t id;
    if(!storage_ready || !protected_key(&id))return false;
    nvs_handle_t h;
    esp_err_t err=nvs_open_from_partition(PART,NS,NVS_READONLY,&h);
    if(err==ESP_ERR_NVS_NOT_FOUND)return true;
    if(err!=ESP_OK)return false;
    // A legacy controller has no claim marker. Never infer first ownership
    // from that absence alone, even if a legacy record is unreadable.
    const char *keys[]={claim_slot.key,admin_slot.key,KEY,NEXT_KEY,OWNED_KEY,
#ifdef LIGHTHOME_HUB_BOOT_LAB
                        owner_slot.key,floor_slot.key,revoke_slot.key,
#endif
                        BRIDGE_KEY,GATEWAY_KEY,PROBE_KEY,ACCESSORY_KEY,HOMEKIT_KEY,
                        phone_slot.key,phone_time.key,phone_revoked.key,power_slot.key};
    bool empty=true;
    for(size_t i=0;i<sizeof(keys)/sizeof(*keys);i++){
        size_t size=0;
        if(nvs_get_blob(h,keys[i],NULL,&size)!=ESP_ERR_NVS_NOT_FOUND){empty=false;break;}
    }
    nvs_close(h);
    return empty;
}
int lh_claim_load(uint8_t *out,size_t cap){
    return bridge_load(&pending_slot,out,cap);
}
bool lh_claim_stage(const uint8_t *data,size_t len){
    return len==sizeof(lh_pending_t) && lh_claim_unused() && bridge_save(&pending_slot,data,len);
}
static bool claim_id(uint8_t id[32]){
    lh_pending_t pending;
    if(lh_claim_load((uint8_t*)&pending,sizeof pending)!=sizeof pending ||
       !pending.size || pending.size>sizeof pending.leaf)return false;
    memcpy(id,pending.id,sizeof pending.id);
    return true;
}
bool lh_claim_committed(void){
#ifdef LIGHTHOME_HUB_BOOT_LAB
    uint8_t revoked;
    if(bridge_load(&revoke_slot,&revoked,1)!=0)return false;
#endif
    uint8_t id[32],marker[32];
    return bridge_load(&claim_slot,marker,sizeof marker)==sizeof marker &&
           claim_id(id) && !memcmp(id,marker,sizeof id);
}
bool lh_claim_mark_used(void){
    uint8_t id[32];
    return lh_claim_unused() && claim_id(id) && bridge_save(&claim_slot,id,sizeof id);
}

#ifdef LIGHTHOME_HUB_BOOT_LAB
// No remote writer. Only the lab provisioning task may create a record.
bool lh_owner_create(const uint8_t *profile,size_t size,uint64_t utc){
    uint64_t previous;
    if(!lh_claim_committed() || !utc || !profile || !size || size>BRIDGE_MAX)return false;
    int floor=bridge_load(&floor_slot,(uint8_t*)&previous,sizeof previous);
    // A power cut between records leaves only a time floor. A retry can
    // finish creating the profile, but can never replace an existing one.
    if(!floor){
        if(!bridge_save(&floor_slot,(const uint8_t*)&utc,sizeof utc))return false;
    }else if(floor!=sizeof previous || utc<previous)return false;
    return bridge_save(&owner_slot,profile,size);
}
int lh_owner_load(uint8_t *profile,size_t cap){
    return lh_claim_committed()?bridge_load(&owner_slot,profile,cap):-1;
}
bool lh_owner_floor(uint64_t *utc){
    return bridge_load(&floor_slot,(uint8_t*)utc,sizeof *utc)==sizeof *utc && *utc!=0;
}
bool lh_owner_advance(uint64_t utc){
    uint64_t previous;
    return lh_claim_committed() && lh_owner_floor(&previous) && utc>=previous &&
        (utc==previous || bridge_save(&floor_slot,(const uint8_t*)&utc,sizeof utc));
}
bool lh_owner_revoke(void){
    const uint8_t revoked=1;
    return lh_claim_committed() && bridge_save(&revoke_slot,&revoked,sizeof revoked);
}
#endif

// Independent of lab ownership and HomeKit. Only the time floor can be
// overwritten. A failed or corrupt revocation read always denies access.
static atomic_flag phone_busy=ATOMIC_FLAG_INIT;
typedef struct { uint64_t utc; uint8_t digest[32]; } phone_floor_t;
_Static_assert(sizeof(phone_floor_t)==40,"phone time floor format");

static int phone_state(phone_floor_t *floor){
    uint8_t marker;
    if(bridge_load(&phone_revoked,&marker,1)!=0)return -1;
    int n=bridge_load(&phone_time,(uint8_t*)floor,sizeof(*floor));
    if(n==0)return 0;
    return n==sizeof(*floor) && floor->utc ? 1 : -1;
}

static int phone_size(void){
    nvs_handle_t h;
    esp_err_t err=nvs_open_from_partition(PART,NS,NVS_READONLY,&h);
    if(err==ESP_ERR_NVS_NOT_FOUND)return 0;
    if(err!=ESP_OK)return -1;
    size_t size=0;
    err=nvs_get_blob(h,phone_slot.key,NULL,&size);
    nvs_close(h);
    if(err==ESP_ERR_NVS_NOT_FOUND)return 0;
    return err==ESP_OK && size>32 && size<=BRIDGE_MAX+32 ? (int)(size-32) : -1;
}

static int phone_load_locked(uint8_t *out,size_t cap,uint8_t *binding){
    phone_floor_t floor;
    uint8_t digest[32];
    int state=phone_state(&floor);
    int n=state<0 ? -1 : bridge_load_bound(&phone_slot,out,cap,binding);
    if(n>0 && (state!=1 || !lh_plan_digest(out,(size_t)n,digest) ||
               memcmp(digest,floor.digest,sizeof digest))){
        lh_wipe(out,cap);
        n=-1;
    }
    return n;
}

int lh_phone_load(uint8_t *out,size_t cap){
    if(!out || !cap || cap>BRIDGE_MAX)return -1;
    lh_wipe(out,cap);
    if(atomic_flag_test_and_set(&phone_busy))return -1;
    int n=phone_load_locked(out,cap,NULL);
    atomic_flag_clear(&phone_busy);
    return n;
}

bool lh_phone_create(const uint8_t *data,size_t len,uint64_t utc){
    if(!utc || !data || !len || len>BRIDGE_MAX || atomic_flag_test_and_set(&phone_busy))return false;
    phone_floor_t previous,next={.utc=utc};
    int state=phone_state(&previous);
    // Persist the authenticated identity digest before storing any profile.
    // After power loss only that exact profile can complete provisioning.
    bool ok=state>=0 && phone_size()==0 && lh_plan_digest(data,len,next.digest) &&
        (!state || (utc>=previous.utc && !memcmp(previous.digest,next.digest,sizeof next.digest))) &&
        ((state && utc==previous.utc) || bridge_save(&phone_time,(const uint8_t*)&next,sizeof next)) &&
        bridge_save(&phone_slot,data,len);
    atomic_flag_clear(&phone_busy);
    return ok;
}

bool lh_phone_floor(uint64_t *utc){
    if(!utc)return false;
    *utc=0;
    if(atomic_flag_test_and_set(&phone_busy))return false;
    phone_floor_t floor;
    bool ok=phone_state(&floor)==1 && phone_size()>0;
    if(ok)*utc=floor.utc;
    atomic_flag_clear(&phone_busy);
    return ok;
}

bool lh_phone_advance(uint64_t utc){
    if(atomic_flag_test_and_set(&phone_busy))return false;
    phone_floor_t floor;
    bool ok=phone_state(&floor)==1 && phone_size()>0 && utc>=floor.utc;
    if(ok && utc>floor.utc){
        floor.utc=utc;
        ok=bridge_save(&phone_time,(const uint8_t*)&floor,sizeof floor);
    }
    atomic_flag_clear(&phone_busy);
    return ok;
}

bool lh_phone_revoke(void){
    if(atomic_flag_test_and_set(&phone_busy))return false;
    const uint8_t marker=1;
    bool ok=storage_ready && phone_size()>0 && bridge_save(&phone_revoked,&marker,sizeof marker);
    atomic_flag_clear(&phone_busy);
    return ok;
}

// Storage only. Authorization and scope validation remain the caller's job.
// Serialize with phone provisioning and revocation. A floor update does not
// change the profile binding. Never persist the phone key in the grant.
typedef struct { uint8_t binding[32],payload[128]; } power_record_t;

static bool power_binding(uint8_t binding[32]){
    int size=phone_size();
    if(size<=0)return false;
    uint8_t *profile=malloc((size_t)size);
    if(!profile)return false;
    bool ok=phone_load_locked(profile,(size_t)size,binding)==size;
    lh_wipe(profile,(size_t)size);
    free(profile);
    return ok;
}

// On creation an absent grant still requires a valid, unrevoked profile.
// Never turn an unreadable or foreign grant into permission to overwrite it.
static int power_read(power_record_t *record,bool creating){
    int n=bridge_load(&power_slot,(uint8_t*)record,sizeof *record);
    if(n==0 && !creating)return 0;
    uint8_t current[32];
    if(n<0 || (n && n<=(int)sizeof record->binding) || !power_binding(current))return -1;
    if(!n){
        memcpy(record->binding,current,sizeof current);
        return 0;
    }
    if(memcmp(record->binding,current,sizeof current))return -1;
    return n-(int)sizeof record->binding;
}

int lh_power_grant_load(uint8_t *out,size_t cap){
    if(!out || !cap || cap>BRIDGE_MAX)return -1;
    lh_wipe(out,cap);
    if(atomic_flag_test_and_set(&phone_busy))return -1;
    power_record_t record;
    int n=power_read(&record,false);
    if(n>0 && (size_t)n>cap)n=-1;
    if(n>0)memcpy(out,record.payload,(size_t)n);
    lh_wipe(&record,sizeof record);
    atomic_flag_clear(&phone_busy);
    return n;
}

bool lh_power_grant_save(const uint8_t *data,size_t len){
    power_record_t record;
    if(!data || !len || len>sizeof record.payload || atomic_flag_test_and_set(&phone_busy))return false;
    bool ok=power_read(&record,true)>=0;
    if(ok){
        memcpy(record.payload,data,len);
        ok=bridge_save(&power_slot,(const uint8_t*)&record,sizeof record.binding+len);
    }
    lh_wipe(&record,sizeof record);
    atomic_flag_clear(&phone_busy);
    return ok;
}

bool lh_power_grant_revoke(void){
    if(!storage_ready || atomic_flag_test_and_set(&phone_busy))return false;
    nvs_handle_t h;
    bool ok=false;
    if(nvs_open_from_partition(PART,NS,NVS_READWRITE,&h)==ESP_OK){
        esp_err_t err=nvs_erase_key(h,power_slot.key);
        ok=err==ESP_ERR_NVS_NOT_FOUND || (err==ESP_OK && nvs_commit(h)==ESP_OK);
        nvs_close(h);
    }
    atomic_flag_clear(&phone_busy);
    return ok;
}
