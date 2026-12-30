#pragma once
#include <stdbool.h>
#include <string.h>

// The Rust onboarding parser owns the check digit, PIN and flow checks.
// Do not turn the short discriminator into a full QR discriminator.
static inline bool lh_manual11(const char *text){
    if(!text||strlen(text)!=11||text[0]>'3')return false;
    for(unsigned i=0;i<11;i++)if(text[i]<'0'||text[i]>'9')return false;
    return true;
}
