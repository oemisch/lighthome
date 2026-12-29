// Explicit, read-only USB diagnostic. Never stores or echoes the generated PSK.
#include "gateway_dtls.h"
#include "wifi.h"
#include "esp_console.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>

extern int lh_gateway_probe(lh_gateway_dtls_t *,uint32_t,uint16_t);
typedef struct {
    char ip[16], identity[129], psk[65];
    uint32_t ids[8];
    unsigned count,margin;
    int results[8];
    SemaphoreHandle_t done;
} probe_t;

static void read_devices(void *ptr) {
    probe_t *p=ptr;
    lh_gateway_dtls_t *client=lh_gateway_open(p->ip,p->identity,p->psk);
    lh_wipe(p->identity,sizeof(p->identity));
    lh_wipe(p->psk,sizeof(p->psk));
    if(client){
        uint16_t mid=(uint16_t)esp_random();
        for(unsigned i=0;i<p->count;i++){
            p->results[i]=lh_gateway_probe(client,p->ids[i],mid++);
            if(p->results[i]<0)break;
        }
        lh_gateway_close(client);
    }
    p->margin=uxTaskGetStackHighWaterMark(NULL);
    xSemaphoreGive(p->done);
    vTaskDelete(NULL);
}

static int probe(int argc,char **argv) {
    if(argc<3 || argc>10 || strlen(argv[1])>=16 || !lh_wifi_ready())return 1;
    probe_t p={0};
    strcpy(p.ip,argv[1]);
    for(int i=2;i<argc;i++){
        char *end=NULL;
        errno=0;
        unsigned long id=strtoul(argv[i],&end,10);
        if(!id || errno || *end || strspn(argv[i],"0123456789")!=strlen(argv[i]))return 1;
        p.results[p.count]=-8;
        p.ids[p.count++]=id;
    }
    int result=1;
    p.done=xSemaphoreCreateBinary();
    if(p.done && lh_hidden_input("Gateway identity",p.identity,sizeof(p.identity)) &&
       lh_hidden_input("Gateway PSK",p.psk,sizeof(p.psk)) &&
       xTaskCreate(read_devices,"gateway-read",16384,&p,4,NULL)==pdPASS){
        xSemaphoreTake(p.done,portMAX_DELAY);
        result=0;
        for(unsigned i=0;i<p.count;i++){
            printf("gateway_slot=%u profile=%d\n",i,p.results[i]);
            if(p.results[i]<=0)result=1;
        }
        printf("gateway_read=%s stack_remaining=%u\n",result?"failed":"passed",p.margin);
    }
    if(p.done)vSemaphoreDelete(p.done);
    lh_wipe(&p,sizeof(p));
    return result;
}

void lh_gateway_register_console(void){
    const esp_console_cmd_t cmd={.command="gateway-read",.help="Read TRADFRI profiles over DTLS: IPv4 ID [ID ...]",.func=probe};
    ESP_ERROR_CHECK(esp_console_cmd_register(&cmd));
}
