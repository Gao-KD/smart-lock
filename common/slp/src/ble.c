#include "slp/ble.h"

#include <string.h>

#include "slp/secure.h"

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* MAC input: "ADV" | ver | flags | eui (LE) | ctr (LE) = 17 bytes. */
static int adv_mac(slp_key_handle_t k, uint8_t ver, uint8_t flags, uint64_t eui, uint32_t ctr,
                   uint8_t out[8])
{
    uint8_t m[17] = { 'A', 'D', 'V', ver, flags };
    for (int i = 0; i < 8; i++) {
        m[5 + i] = (uint8_t)(eui >> (8 * i));
    }
    put32(m + 13, ctr);
    return slp_app_mac(k, eui, m, sizeof(m), out);
}

int slb_adv_build(slp_key_handle_t k_link, uint64_t eui, uint8_t flags, uint32_t ctr,
                  uint8_t out[SLB_ADV_LEN])
{
    uint8_t mac[8];
    int rc = adv_mac(k_link, SLB_ADV_VERSION, flags, eui, ctr, mac);
    if (rc != SLP_OK) {
        return rc;
    }
    uint8_t *p = out;
    *p++ = 0x02; *p++ = 0x01; *p++ = 0x06;
    *p++ = 21;   *p++ = 0xFF;
    *p++ = (uint8_t)SLB_COMPANY_ID; *p++ = (uint8_t)(SLB_COMPANY_ID >> 8);
    *p++ = SLB_ADV_VERSION;
    *p++ = flags;
    for (int i = 0; i < 8; i++) {
        *p++ = (uint8_t)(eui >> (8 * i));
    }
    put32(p, ctr);
    p += 4;
    memcpy(p, mac, 4);
    return SLP_OK;
}

int slb_adv_parse(const uint8_t *data, size_t len, slb_adv_t *out)
{
    size_t i = 0;
    while (i < len) {
        uint8_t l = data[i];
        if (l == 0 || i + 1 + l > len) {
            return SLP_ERR_FORMAT;
        }
        const uint8_t *ad = data + i + 1;
        if (ad[0] == 0xFF && l == 21 && (uint16_t)(ad[1] | ad[2] << 8) == SLB_COMPANY_ID) {
            out->version = ad[3];
            out->flags = ad[4];
            out->eui = 0;
            for (int k = 0; k < 8; k++) {
                out->eui |= (uint64_t)ad[5 + k] << (8 * k);
            }
            out->ctr = get32(ad + 13);
            memcpy(out->mac, ad + 17, 4);
            return out->version == SLB_ADV_VERSION ? SLP_OK : SLP_ERR_FORMAT;
        }
        i += 1u + l;
    }
    return SLP_ERR_FORMAT;
}

int slb_adv_verify(slp_key_handle_t k_link, const slb_adv_t *a)
{
    uint8_t mac[8];
    int rc = adv_mac(k_link, a->version, a->flags, a->eui, a->ctr, mac);
    if (rc != SLP_OK) {
        return rc;
    }
    uint8_t diff = 0;
    for (int i = 0; i < 4; i++) {
        diff |= (uint8_t)(mac[i] ^ a->mac[i]);
    }
    return diff ? SLP_ERR_FORMAT : SLP_OK;
}

/* ---- phone key ---- */

int slb_phone_key(slp_key_handle_t k_app, uint64_t eui, const uint8_t pub[SLB_PH_PUB_LEN], uint8_t out[16])
{
    uint8_t m[3 + SLB_PH_PUB_LEN] = { 'B', 'K', '1' };
    memcpy(m + 3, pub, SLB_PH_PUB_LEN);
    int rc = slp_app_mac(k_app, eui, m, sizeof(m), out);
    if (rc != SLP_OK) {
        return rc;
    }
    m[2] = '2';
    return slp_app_mac(k_app, eui, m, sizeof(m), out + 8);
}

static int proof(char label, slp_key_handle_t k_ph, uint64_t eui, const uint8_t pub[SLB_PH_PUB_LEN],
                 const uint8_t nonce_l[SLB_PH_NONCE_LEN], const uint8_t nonce_p[SLB_PH_NONCE_LEN], uint8_t out[8])
{
    uint8_t m[3 + SLB_PH_PUB_LEN + 2 * SLB_PH_NONCE_LEN] = { 'B', 'K', (uint8_t)label };
    memcpy(m + 3, pub, SLB_PH_PUB_LEN);
    memcpy(m + 3 + SLB_PH_PUB_LEN, nonce_l, SLB_PH_NONCE_LEN);
    memcpy(m + 3 + SLB_PH_PUB_LEN + SLB_PH_NONCE_LEN, nonce_p, SLB_PH_NONCE_LEN);
    return slp_app_mac(k_ph, eui, m, sizeof(m), out);
}

int slb_phone_proof(slp_key_handle_t k_ph, uint64_t eui, const uint8_t pub[SLB_PH_PUB_LEN],
                    const uint8_t nonce_l[SLB_PH_NONCE_LEN], const uint8_t nonce_p[SLB_PH_NONCE_LEN],
                    uint8_t out[8])
{
    return proof('O', k_ph, eui, pub, nonce_l, nonce_p, out);
}

int slb_phone_maint_proof(slp_key_handle_t k_ph, uint64_t eui, const uint8_t pub[SLB_PH_PUB_LEN],
                          const uint8_t nonce_l[SLB_PH_NONCE_LEN], const uint8_t nonce_p[SLB_PH_NONCE_LEN],
                          uint8_t out[8])
{
    return proof('M', k_ph, eui, pub, nonce_l, nonce_p, out);
}

int slb_phone_result_mac(slp_key_handle_t k_ph, uint64_t eui, uint8_t result,
                         const uint8_t nonce_l[SLB_PH_NONCE_LEN], const uint8_t nonce_p[SLB_PH_NONCE_LEN],
                         uint8_t out[8])
{
    uint8_t m[4 + 2 * SLB_PH_NONCE_LEN] = { 'B', 'K', 'R', result };
    memcpy(m + 4, nonce_l, SLB_PH_NONCE_LEN);
    memcpy(m + 4 + SLB_PH_NONCE_LEN, nonce_p, SLB_PH_NONCE_LEN);
    return slp_app_mac(k_ph, eui, m, sizeof(m), out);
}
