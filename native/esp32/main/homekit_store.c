// HomeKit SDK platform adapter. Neither SDK partition name is an NVS
// partition. The SDK cannot erase a namespace or touch controller credentials.
#include "homekit_store.h"
#include "vault.h"
#include "hidden_input.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#ifdef ESP_PLATFORM
#include <hap_platform_keystore.h>
#endif

// The pinned SDK uses 16 packed controller records and 32-bit accessory IDs.
// Persist only byte arrays so that layout does not depend on compiler padding.
typedef struct { uint8_t present,info[97]; } controller_t;
typedef struct { char key[33]; uint8_t aid[4]; } mapping_t;
typedef struct {
    char id[5];
    uint8_t salt[16],verifier[384];
    uint8_t identity,acc_id[6],ltska[32],ltpka[32];
    uint8_t config_num[4],cur_aid[4],state_num[2],fw_len,fw_rev[64];
    controller_t controllers[16];
    uint8_t count;
    mapping_t mappings[128];
} snapshot_t;
_Static_assert(sizeof(snapshot_t)==6856,"HomeKit v1 snapshot layout");
static size_t encoded_size(const snapshot_t *s){
    return offsetof(snapshot_t,mappings)+s->count*sizeof(mapping_t);
}
static atomic_flag busy=ATOMIC_FLAG_INIT;
static atomic_bool failed,initialized;
static char runtime[]="lh_hap",factory[]="lh_factory";

static bool valid_id(const char *id){
    if(!id || id[4])return false;
    for(int i=0;i<4;i++)
        if(!(id[i]>='0'&&id[i]<='9') && !(id[i]>='A'&&id[i]<='Z'))return false;
    return true;
}
static bool nonzero(const uint8_t *data,size_t size){
    uint8_t any=0;
    for(size_t i=0;i<size;i++)any|=data[i];
    return any!=0;
}
static int read_snapshot(snapshot_t *s){
    if(!s)return -1;
    int n=lh_homekit_vault_load((uint8_t*)s,sizeof(*s));
    if(n<=0)return n;
    if(s->count>128 || (size_t)n!=encoded_size(s) || !valid_id(s->id) ||
       s->fw_len>sizeof(s->fw_rev) || s->identity>1)return -1;
    for(unsigned i=0;i<s->count;i++)
        if(!s->identity || !s->mappings[i].key[0] || s->mappings[i].key[32])return -1;
    for(unsigned i=0;i<16;i++)
        if(s->controllers[i].present && (!s->identity || s->controllers[i].present!=1))return -1;
    return 1;
}
static bool save_snapshot(snapshot_t *s){
    return lh_homekit_vault_save((uint8_t*)s,encoded_size(s));
}
static void wipe_snapshot(snapshot_t *s){
    if(s){lh_wipe(s,sizeof(*s));free(s);}
}
static void release_snapshot(snapshot_t *s){
    wipe_snapshot(s);
    atomic_flag_clear(&busy);
}
int lh_homekit_store_status(void){
    // A read-only status check may observe either side of an atomic NVS
    // update. It must never take the writer lock away from a pairing.

    snapshot_t *s=malloc(sizeof(*s));
    int status=read_snapshot(s);
    wipe_snapshot(s);
    return status;
}
bool lh_homekit_store_provision(const char id[5],const uint8_t salt[16],const uint8_t verifier[384]){
    if(!valid_id(id) || !salt || !verifier || !nonzero(salt,16) || !nonzero(verifier,384) ||
       atomic_flag_test_and_set(&busy))return false;
    snapshot_t *s=malloc(sizeof(*s));
    bool ok=read_snapshot(s)==0;
    if(ok){
        memset(s,0,sizeof(*s));
        memcpy(s->id,id,5);
        memcpy(s->salt,salt,16);
        memcpy(s->verifier,verifier,384);
        ok=save_snapshot(s) && read_snapshot(s)==1 && !memcmp(s->id,id,5) &&
            !memcmp(s->salt,salt,16) && !memcmp(s->verifier,verifier,384);
    }
    release_snapshot(s);
    return ok;
}
bool lh_homekit_store_ok(void){return initialized && !failed;}
static int fault(void){failed=true;return -1;}

char *hap_platform_keystore_get_nvs_partition_name(void){return runtime;}
char *hap_platform_keystore_get_factory_nvs_partition_name(void){return factory;}
int hap_platform_keystore_init_partition(const char *part,bool read_only){
    if(part!=(read_only?factory:runtime) || failed || lh_homekit_store_status()!=1)return fault();
    initialized=true;
    return 0;
}

// Provisioning and status are separate from the SDK. No flash reads or
// writes occur on characteristic access or change notification.
static int controller_index(const char *key){
    if(key[0]>='0' && key[0]<='9' && !key[1])return key[0]-'0';
    if(key[0]=='1' && key[1]>='0' && key[1]<='5' && !key[2])return 10+key[1]-'0';
    return -1;
}
static int copy_out(void *data,size_t len,uint8_t *out,size_t *size){
    if(!len)return -1;
    if(*size<len)return fault();
    memcpy(out,data,len);
    *size=len;
    return 0;
}
static int read_key(snapshot_t *s,const char *part,const char *ns,const char *key,uint8_t *out,size_t *size){
#define READ_FIELD(field) if(!strcmp(key,#field))return copy_out(s->field,sizeof(s->field),out,size)
    if(part==factory && !strcmp(ns,"hap_setup")){
        if(!strcmp(key,"setup_id"))return copy_out(s->id,5,out,size);
        if(!strcmp(key,"setup_salt"))return copy_out(s->salt,16,out,size);
        if(!strcmp(key,"setup_verifier"))return copy_out(s->verifier,384,out,size);
        return -1;
    }
    if(part!=runtime)return fault();
    if(!strcmp(ns,"hap_ctrl")){
        int index=controller_index(key);
        if(index<0)return fault();
        controller_t *c=&s->controllers[index];
        return c->present?copy_out(c->info,sizeof(c->info),out,size):-1;
    }
    if(strcmp(ns,"hap_main"))return fault();
    if(!s->identity)return -1;
    READ_FIELD(acc_id);
    READ_FIELD(ltska);
    READ_FIELD(ltpka);
    READ_FIELD(config_num);
    READ_FIELD(cur_aid);
    READ_FIELD(state_num);
#undef READ_FIELD
    if(!strcmp(key,"fw_rev"))return copy_out(s->fw_rev,s->fw_len,out,size);
    for(unsigned i=0;i<s->count;i++)
        if(!strcmp(key,s->mappings[i].key))return copy_out(s->mappings[i].aid,4,out,size);
    return -1;
}
int hap_platform_keystore_get(const char *part,const char *ns,const char *key,uint8_t *out,size_t *size){
    if(!lh_homekit_store_ok() || !ns || !key || !out || !size || atomic_flag_test_and_set(&busy))return fault();
    snapshot_t *s=malloc(sizeof(*s));
    int result=read_snapshot(s)==1?read_key(s,part,ns,key,out,size):fault();
    release_snapshot(s);
    return result;
}

// The SDK creates the identity in three calls. Commit them together so a
// power cut cannot leave a valid accessory ID with missing signing keys.
static uint8_t staged_id[6],staged_secret[32];
static unsigned stage;
static bool update(snapshot_t *s,const char *ns,const char *key,const uint8_t *data,size_t len){
    if(!strcmp(ns,"hap_ctrl")){
        int index=controller_index(key);
        if(index<0 || !s->identity)return false;
        controller_t *c=&s->controllers[index];
        if(!data)lh_wipe(c,sizeof(*c));
        else{
            if(len!=sizeof(c->info))return false;
            memcpy(c->info,data,len);
            c->present=1;
        }
        return save_snapshot(s);
    }
    if(strcmp(ns,"hap_main") || !data)return false;
    if(!s->identity){
        if(!stage && !strcmp(key,"acc_id") && len==6){
            memcpy(staged_id,data,len);stage=1;return true;
        }
        if(stage==1 && !strcmp(key,"ltska") && len==32){
            memcpy(staged_secret,data,len);stage=2;return true;
        }
        if(stage!=2 || strcmp(key,"ltpka") || len!=32)return false;
        memcpy(s->acc_id,staged_id,6);
        memcpy(s->ltska,staged_secret,32);
        memcpy(s->ltpka,data,32);
        s->identity=1;
        // Initial values from the SDK database, little endian.
        s->cur_aid[0]=s->config_num[0]=s->state_num[0]=1;
        return save_snapshot(s);
    }
    if(!strcmp(key,"acc_id") || !strcmp(key,"ltpka") || !strcmp(key,"ltska"))return false;
    if(!strcmp(key,"fw_rev")){
        if(!len || len>sizeof(s->fw_rev))return false;
        memset(s->fw_rev,0,sizeof(s->fw_rev));
        memcpy(s->fw_rev,data,len);
        s->fw_len=(uint8_t)len;
    }else{
        uint8_t *target;
        if(!strcmp(key,"state_num")){
            if(len!=2)return false;
            target=s->state_num;
        }else{
            if(len!=4)return false;
            if(!strcmp(key,"config_num"))target=s->config_num;
            else if(!strcmp(key,"cur_aid"))target=s->cur_aid;
            else{
                if(!*key || strlen(key)>32 || s->count>=128)return false;
                for(unsigned i=0;i<s->count;i++)if(!strcmp(key,s->mappings[i].key))return false;
                mapping_t *m=&s->mappings[s->count++];
                strcpy(m->key,key);
                target=m->aid;
            }
        }
        memcpy(target,data,len);
    }
    return save_snapshot(s);
}
static int change(const char *part,const char *ns,const char *key,const uint8_t *data,size_t len){
    if(!lh_homekit_store_ok() || part!=runtime || !ns || !key || atomic_flag_test_and_set(&busy))return fault();
    snapshot_t *s=malloc(sizeof(*s));
    bool ok=read_snapshot(s)==1 && update(s,ns,key,data,len);
    if(!ok || s->identity){
        lh_wipe(staged_secret,sizeof(staged_secret));stage=0;
    }
    if(!ok)fault();
    release_snapshot(s);
    return ok?0:-1;
}
int hap_platform_keystore_set(const char *part,const char *ns,const char *key,const uint8_t *data,size_t len){
    return data && len?change(part,ns,key,data,len):fault();
}
int hap_platform_keystore_delete(const char *part,const char *ns,const char *key){
    return change(part,ns,key,NULL,0);
}
int hap_platform_keystore_delete_namespace(const char *part,const char *ns){
    (void)part;(void)ns;return -1;
}
// Spelling is part of the SDK ABI.
int hap_platfrom_keystore_erase_partition(const char *part){(void)part;return -1;}
