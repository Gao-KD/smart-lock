/*
 * Interop vectors of docs/ble/lock-firmware-guide.md (section "测试向量"),
 * pinned here and in common/slpgo/ble/vectors_test.go. A lock firmware
 * written from the guide must produce / accept exactly these bytes.
 */
#include <stdio.h>
#include <string.h>

#include "slp/app.h"
#include "slp/ble.h"
#include "slp/crypto_host.h"
#include "slp/frame.h"
#include "slp/secure.h"
#include "unit.h"

#define KL   1u
#define KA   2u
#define LOCK 0x5A00000000010203ull
#define GW   0x6A00000000000101ull

static int same(const uint8_t *d, size_t n, const char *hex)
{
    char s[300];
    if (2 * n + 1 > sizeof(s)) return 0;
    for (size_t i = 0; i < n; i++) snprintf(s + 2 * i, 3, "%02x", d[i]);
    s[2 * n] = 0;
    if (strcmp(s, hex)) {
        fprintf(stderr, "  got  %s\n  want %s\n", s, hex);
        return 0;
    }
    return 1;
}

static size_t frame(slp_key_handle_t k, uint64_t sender, uint8_t type, bool ack, uint8_t seq, uint32_t fc,
                    const uint8_t *p, size_t n, uint8_t *out)
{
    slp_frame_t f = {.type = type, .security = true, .ack_request = ack, .seq = seq, .pan_id = SLB_PAN,
                     .dst_mode = SLP_ADDR_NONE, .src_mode = SLP_ADDR_NONE, .frame_counter = fc,
                     .key_id = SLP_KEY_LINK, .payload = p, .payload_len = n};
    size_t len = 0;
    CHECK_EQ(slp_frame_encode_secure(k, sender, &f, out, SLP_MAX_FRAME_LEN, &len), SLP_OK);
    return len;
}

static void test_vectors(void)
{
    uint8_t b[SLP_MAX_FRAME_LEN], ad[SLB_ADV_LEN];
    size_t n;
    CHECK_EQ(slb_adv_build(KL, LOCK, SLB_ADV_F_ANY | SLB_ADV_F_ALARM, 0x01020304, ad), SLP_OK);
    CHECK(same(ad, sizeof(ad), "02010615ffffff0103030201000000005a04030201c20496d2"));

    const uint8_t req[12] = {SLB_MAC_AUTH_REQ, 1, 2, 3, 4, 5, 6, 7, 8, SLB_AUTH_BOOT, 0, 0};
    n = frame(KL, LOCK, SLP_FT_MAC_CMD, false, 1, 0x100, req, sizeof(req), b);
    CHECK(same(b, n, "0c0001e5b100010000017df0a8eec2269a45094e0a15d2d44368def1"));

    const uint8_t rsp[14] = {SLB_MAC_AUTH_RSP, 1, 2, 3, 4, 5, 6, 7, 8, 0x00, 0x4b, 0x2d, 0x69, SLB_ROLE_PRIMARY};
    n = frame(KL, GW, SLP_FT_MAC_CMD, false, 1, 0x1000, rsp, sizeof(rsp), b);
    CHECK(same(b, n, "0c0001e5b100100000012981b89ca3b57c8426aa0f3be9958e41747d9356"));

    uint8_t a[64];
    slp_app_writer_t w;
    slp_app_hdr_t h = {SLP_CMD_UNLOCK, 1001, 1764576030};
    slp_app_begin(&w, a, sizeof(a), &h);
    slp_app_put_u16(&w, SLP_TLV_DURATION_S, 5);
    CHECK(same(a, w.len, "01e90300001e4b2d6902020500"));
    size_t sl;
    CHECK_EQ(slp_app_seal_down(KA, LOCK, a, w.len, sizeof(a), &sl), SLP_OK);
    CHECK(same(a, sl, "01e90300001e4b2d69ceb2f4bec8d6b707de6c43a5"));
    n = frame(KL, GW, SLP_FT_DATA, true, 2, 0x1001, a, sl, b);
    CHECK(same(b, n, "2a0002e5b101100000016e4326684ab7768c1ce7586f0850709f1a9b0117ed96f51b2e0b4c"));

    n = frame(KL, LOCK, SLP_FT_ACK, false, 2, 0x101, NULL, 0, b);
    CHECK(same(b, n, "0b0002e5b10101000001da000dcafac9"));

    slp_app_hdr_t h2 = {SLP_RSP_RESULT, 1001, 0};
    slp_app_begin(&w, a, sizeof(a), &h2);
    slp_app_put_u8(&w, SLP_TLV_RESULT, SLP_RESULT_OK);
    CHECK(same(a, w.len, "80e903000000000000010100"));
    CHECK_EQ(slp_app_seal_up(KA, LOCK, 7, a, w.len, sizeof(a), &sl), SLP_OK);
    CHECK(same(a, sl, "0700000080e9030000000000006bedda2fffcf94511539f8"));
    n = frame(KL, LOCK, SLP_FT_DATA, true, 3, 0x102, a, sl, b);
    CHECK(same(b, n, "2a0003e5b1020100000132ac3d29746244d51cb388a13e07a4530637a993610532fec1e2fb0d93cd"));

    const uint8_t t[4] = {0x01, 0x4b, 0x2d, 0x69};
    n = frame(KL, GW, SLP_FT_ACK, false, 3, 0x1002, t, sizeof(t), b);
    CHECK(same(b, n, "0b0003e5b102100000017404cd8a724e97d35192"));

    uint8_t mac[8];
    CHECK_EQ(slp_app_mac(KL, LOCK, (const uint8_t *)"ADV", 3, mac), SLP_OK);
    CHECK(same(mac, 8, "bf5ef13ce2f6a725"));
}

int main(void)
{
    slp_host_key_set(KL, (const uint8_t *)"0123456789abcdef");
    slp_host_key_set(KA, (const uint8_t *)"fedcba9876543210");
    RUN(test_vectors);
    UNIT_DONE();
}
