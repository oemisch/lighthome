#include <assert.h>
#include <stdio.h>
#include "../main/dcl_path.h"
#define SKID "0123456789ABCDEF0123456789ABCDEF01234567"
#define CSKID "01:23:45:67:89:AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67"
int main(void){
    assert(lh_dcl_allowed_path("/dcl/pki/certificates/MAGa%2B%2F%3D/" CSKID));
    assert(lh_dcl_allowed_path("/dcl/pki/revocation-points/" SKID));
    assert(lh_dcl_allowed_path("/dcl/pki/revocation-points/" CSKID));
    assert(!lh_dcl_allowed_path("https://example.test/dcl/pki/revocation-points/" SKID));
    assert(!lh_dcl_allowed_path("/dcl/pki/certificates/../" SKID));
    assert(!lh_dcl_allowed_path("/dcl/pki/certificates/%2E%2E/" SKID));
    assert(!lh_dcl_allowed_path("/dcl/pki/certificates/a/b/" SKID));
    assert(!lh_dcl_allowed_path("/dcl/pki/certificates/a/" SKID "?x=1"));
    assert(!lh_dcl_allowed_path("/dcl/pki/revocation-points/" SKID "/"));
    assert(!lh_dcl_allowed_path("/dcl/pki/revocation-points/"));
    assert(lh_crl_url_allowed("https://example.test/issuer.crl"));
    assert(!lh_crl_url_allowed("http://example.test/issuer.crl"));
    assert(!lh_crl_url_allowed("https://user@example.test/issuer.crl"));
    assert(!lh_crl_url_allowed("https://127.0.0.1/issuer.crl"));
    assert(!lh_crl_url_allowed("https://localhost/issuer.crl"));
    assert(!lh_crl_url_allowed("https://example.test:443/issuer.crl"));
    assert(!lh_crl_url_allowed("https://example.test/issuer.crl#fragment"));
    assert(!lh_crl_url_allowed("https://example.test/issuer.crl\n"));
    puts("DCL fixed MainNet path and CRL URL policies passed");
}
