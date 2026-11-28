#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <icmpapi.h>

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ASSERT_TRUE(cond, msg, ...) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL: " msg "\n", ##__VA_ARGS__); \
        return 1; \
    } \
} while (0)

static uint16_t icmp_checksum(const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    uint32_t sum = 0;
    while (len > 1) {
        sum += (uint32_t)((p[0] << 8) | p[1]);
        p += 2;
        len -= 2;
    }
    if (len == 1) sum += (uint32_t)(p[0] << 8);
    while (sum >> 16) sum = (sum & 0xFFFFU) + (sum >> 16);
    return htons((uint16_t)(~sum & 0xFFFFU));
}

static bool test_icmp_send_echo(const char *ip_str, DWORD timeout_ms, bool expect_reply) {
    HANDLE h = IcmpCreateFile();
    if (h == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "IcmpCreateFile failed err=%lu\n", GetLastError());
        return false;
    }
    const char payload[] = "BambuS1IcmpTest";
    BYTE reply_buf[sizeof(ICMP_ECHO_REPLY) + 64];
    memset(reply_buf, 0, sizeof(reply_buf));

    DWORD n = IcmpSendEcho(h, inet_addr(ip_str), (LPVOID)payload, (WORD)strlen(payload),
                           NULL, reply_buf, sizeof(reply_buf), timeout_ms);
    DWORD err = GetLastError();
    IcmpCloseHandle(h);

    if (expect_reply) {
        if (n == 0) {
            fprintf(stderr, "IcmpSendEcho(%s) failed n=0 err=%lu\n", ip_str, err);
            return false;
        }
        PICMP_ECHO_REPLY rep = (PICMP_ECHO_REPLY)reply_buf;
        if (rep->Status != IP_SUCCESS) {
            fprintf(stderr, "IcmpSendEcho(%s) bad status=%lu\n", ip_str, rep->Status);
            return false;
        }
        printf("[PASS] IcmpSendEcho(%s): replies=%lu status=%lu rtt=%lums bytes=%u\n",
               ip_str, n, rep->Status, rep->RoundTripTime, rep->DataSize);
        return true;
    } else {
        if (n != 0) {
            fprintf(stderr, "IcmpSendEcho(%s) unexpectedly replied n=%lu\n", ip_str, n);
            return false;
        }
        printf("[PASS] IcmpSendEcho(%s): timed out cleanly (n=0 err=%lu)\n", ip_str, err);
        return true;
    }
}

static bool test_raw_icmp(const char *ip_str, uint16_t seq, int timeout_ms, bool expect_reply) {
    SOCKET s = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    if (s == INVALID_SOCKET) {
        fprintf(stderr, "socket(AF_INET, SOCK_RAW, IPPROTO_ICMP) failed wsa=%d\n", WSAGetLastError());
        return false;
    }

    uint8_t req[64];
    memset(req, 0, sizeof(req));
    const char body[] = "BoostAsioPath";
    size_t icmp_len = 8 + strlen(body);
    uint16_t id = htons((uint16_t)(GetCurrentProcessId() & 0xFFFF));
    uint16_t nseq = htons(seq);
    req[0] = 8; /* Echo Request */
    req[1] = 0;
    memcpy(req + 4, &id, 2);
    memcpy(req + 6, &nseq, 2);
    memcpy(req + 8, body, strlen(body));
    uint16_t csum = icmp_checksum(req, icmp_len);
    memcpy(req + 2, &csum, 2);

    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_addr.s_addr = inet_addr(ip_str);

    int sent = sendto(s, (const char *)req, (int)icmp_len, 0,
                      (struct sockaddr *)&dst, sizeof(dst));
    if (sent != (int)icmp_len) {
        fprintf(stderr, "sendto(%s) failed sent=%d wsa=%d\n", ip_str, sent, WSAGetLastError());
        closesocket(s);
        return false;
    }

    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(s, &rfds);
    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;

    int sel = select(0, &rfds, NULL, NULL, &tv);
    if (!expect_reply) {
        closesocket(s);
        if (sel != 0) {
            fprintf(stderr, "raw ICMP (%s) expected timeout, got sel=%d\n", ip_str, sel);
            return false;
        }
        printf("[PASS] raw SOCK_RAW ICMP(%s): timed out cleanly after %dms\n", ip_str, timeout_ms);
        return true;
    }

    if (sel <= 0) {
        fprintf(stderr, "raw ICMP (%s) select failed sel=%d wsa=%d\n", ip_str, sel, WSAGetLastError());
        closesocket(s);
        return false;
    }

    uint8_t rx[1024];
    struct sockaddr_in from;
    int fromlen = sizeof(from);
    memset(&from, 0, sizeof(from));
    int r = recvfrom(s, (char *)rx, sizeof(rx), 0, (struct sockaddr *)&from, &fromlen);
    closesocket(s);

    if (r < 28) {
        fprintf(stderr, "raw ICMP (%s) short recv r=%d wsa=%d\n", ip_str, r, WSAGetLastError());
        return false;
    }
    if ((rx[0] >> 4) != 4 || rx[9] != IPPROTO_ICMP) {
        fprintf(stderr, "raw ICMP (%s) invalid IPv4 header ver=%d proto=%d\n",
                ip_str, rx[0] >> 4, rx[9]);
        return false;
    }
    size_t ihl = (size_t)(rx[0] & 0x0F) * 4;
    if (ihl < 20 || (int)(ihl + 8) > r) {
        fprintf(stderr, "raw ICMP (%s) invalid ihl=%zu r=%d\n", ip_str, ihl, r);
        return false;
    }
    const uint8_t *icmp = rx + ihl;
    size_t rx_icmp_len = (size_t)r - ihl;
    if (icmp[0] != 0 || icmp[1] != 0) {
        fprintf(stderr, "raw ICMP (%s) expected type=0 code=0, got %u/%u\n",
                ip_str, icmp[0], icmp[1]);
        return false;
    }
    if (memcmp(icmp + 4, &id, 2) != 0 || memcmp(icmp + 6, &nseq, 2) != 0 ||
        rx_icmp_len != icmp_len || memcmp(icmp + 8, body, strlen(body)) != 0) {
        fprintf(stderr, "raw ICMP (%s) reply id/seq/payload mismatch\n", ip_str);
        return false;
    }
    if (icmp_checksum(icmp, rx_icmp_len) != 0) {
        fprintf(stderr, "raw ICMP (%s) bad reply checksum\n", ip_str);
        return false;
    }

    char src_buf[32] = {0};
    snprintf(src_buf, sizeof(src_buf), "%s", inet_ntoa(from.sin_addr));
    printf("[PASS] raw SOCK_RAW ICMP(%s): %d bytes from %s (ihl=%zu id=0x%04x seq=%u csum=ok)\n",
           ip_str, r, src_buf, ihl, ntohs(id), seq);
    return true;
}

static void find_gateway_or_fallback(char *out, size_t out_sz) {
    snprintf(out, out_sz, "127.0.0.2");
    ULONG sz = 0;
    if (GetAdaptersInfo(NULL, &sz) == ERROR_BUFFER_OVERFLOW && sz > 0) {
        PIP_ADAPTER_INFO info = (PIP_ADAPTER_INFO)malloc(sz);
        if (info && GetAdaptersInfo(info, &sz) == NO_ERROR) {
            for (PIP_ADAPTER_INFO p = info; p; p = p->Next) {
                const char *gw = p->GatewayList.IpAddress.String;
                if (gw[0] && strcmp(gw, "0.0.0.0") != 0 && strcmp(gw, "::") != 0) {
                    snprintf(out, out_sz, "%s", gw);
                    break;
                }
            }
        }
        free(info);
    }
}

int main(void) {
    WSADATA wsa;
    ASSERT_TRUE(WSAStartup(MAKEWORD(2, 2), &wsa) == 0, "WSAStartup failed");

    ASSERT_TRUE(test_icmp_send_echo("127.0.0.1", 1000, true), "IcmpSendEcho 127.0.0.1 failed");
    ASSERT_TRUE(test_raw_icmp("127.0.0.1", 1, 1000, true), "raw ICMP 127.0.0.1 failed");

    char target2[64];
    find_gateway_or_fallback(target2, sizeof(target2));
    printf("Secondary reachable target: %s\n", target2);
    ASSERT_TRUE(test_icmp_send_echo(target2, 1000, true), "IcmpSendEcho %s failed", target2);
    ASSERT_TRUE(test_raw_icmp(target2, 2, 1000, true), "raw ICMP %s failed", target2);

    ASSERT_TRUE(test_icmp_send_echo("192.0.2.1", 800, false), "IcmpSendEcho 192.0.2.1 should timeout");
    ASSERT_TRUE(test_raw_icmp("192.0.2.1", 3, 800, false), "raw ICMP 192.0.2.1 should timeout");

    WSACleanup();
    printf("ALL ICMP TESTS PASSED\n");
    return 0;
}
