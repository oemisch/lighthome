#include "../main/zigbee_inventory.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
int main(void)
{
    uint8_t ieee[8]={8,7,6,5,4,3,2,1};char text[17];
    assert(lh_zigbee_inventory_identity(ieee,text));
    assert(!strcmp(text,"0102030405060708"));
    memset(ieee,0,8);assert(!lh_zigbee_inventory_identity(ieee,text));
    memset(ieee,255,8);assert(!lh_zigbee_inventory_identity(ieee,text));
    ieee[1]=0x42;assert(lh_zigbee_inventory_identity(ieee,text));
    assert(!strcmp(text,"ffffffffffff42ff"));
    puts("Zigbee identity byte order and invalid address rejection passed");
}
