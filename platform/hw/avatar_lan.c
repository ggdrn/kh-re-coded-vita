#include "log.h"

#include <psp2/kernel/rng.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/net/netctl.h>
#include <psp2/sysmodule.h>
#include <stdint.h>
#include <string.h>

enum {
    AVATAR_PORT = 32770,
    CARD_SIZE = 0x70,
    CARD_MAC = 0x5e,
    PEER_LIMIT = 30,
    NET_POOL_SIZE = 1024 * 1024,
};

typedef struct {
    uint8_t signature[8];
    _Alignas(uint32_t) uint8_t card[CARD_SIZE];
} AvatarPacket;

static const uint8_t s_signature[] = { 'K', 'H', 'R', 'C', 'T', 'A', 'G', 1 };
static _Alignas(64) uint8_t s_net_memory[NET_POOL_SIZE];
static AvatarPacket s_offer;
static uint8_t s_seen[PEER_LIMIT][6];
static unsigned s_seen_count;
static int s_socket = -1, s_active, s_net_owned, s_ctl_owned;
static uint64_t s_next_offer;
static uint32_t s_ip, s_mask;

extern int IsPlayerCardValid(void *card);
extern int AddReceivedPlayerCard(void *card);
extern int TestContextFlagBit(int index);
extern uint8_t *gWirelessMenuWork;
extern int __real_TickConnectState(void);
extern void __real_FreePanelBuffers(void);

void kh_avatar_lan_end(void)
{
    s_active = 0;
    if (s_socket >= 0) {
        sceNetSocketClose(s_socket);
        s_socket = -1;
    }
    if (s_ctl_owned)
        sceNetCtlTerm();
    if (s_net_owned)
        sceNetTerm();
    s_ctl_owned = s_net_owned = 0;
}

void kh_avatar_lan_begin(const void *card)
{
    kh_avatar_lan_end();
    SceNetInitParam init = { s_net_memory, sizeof(s_net_memory), 0 };
    SceNetSockaddrIn address = {
        .sin_len = sizeof(address),
        .sin_family = SCE_NET_AF_INET,
        .sin_port = sceNetHtons(AVATAR_PORT),
    };
    int error = sceSysmoduleIsLoaded(SCE_SYSMODULE_NET);
    if (error != SCE_SYSMODULE_LOADED) {
        error = sceSysmoduleLoadModule(SCE_SYSMODULE_NET);
        if (error < 0)
            goto unavailable;
    }
    if ((int32_t)sceNetShowNetstat() == (int32_t)SCE_NET_ERROR_ENOTINIT) {
        error = sceNetInit(&init);
        if (error < 0)
            goto unavailable;
        s_net_owned = 1;
    }
    error = sceNetCtlInit();
    if (error < 0 && (uint32_t)error != 0x80412102u) /* SCE_NET_CTL_ERROR_NOT_TERMINATED */
        goto unavailable;
    s_ctl_owned = error == 0;
    error = sceNetSocket("Re:coded Tag", SCE_NET_AF_INET, SCE_NET_SOCK_DGRAM, SCE_NET_IPPROTO_UDP);
    if (error < 0)
        goto unavailable;
    s_socket = error;
    const int enabled = 1;
    error = sceNetSetsockopt(s_socket, SCE_NET_SOL_SOCKET, SCE_NET_SO_BROADCAST, &enabled, sizeof(enabled));
    if (error < 0)
        goto unavailable;
    error = sceNetBind(s_socket, (const SceNetSockaddr *)&address, sizeof(address));
    if (error < 0)
        goto unavailable;

    memcpy(s_offer.signature, s_signature, sizeof(s_signature));
    memcpy(s_offer.card, card, CARD_SIZE);
    /* Use a session identifier where the DS protocol stores a MAC address. */
    uint8_t *id = s_offer.card + CARD_MAC;
    error = sceKernelGetRandomNumber(id, 6);
    if (error < 0)
        goto unavailable;
    id[0] = (uint8_t)((id[0] & 0xfc) | 2);
    s_ip = s_mask = 0;
    s_seen_count = 0;
    s_next_offer = 0;
    s_active = 1;
    LOG("avatar: Tag Mode listening on local Wi-Fi");
    return;

unavailable:
    LOG("avatar: local Wi-Fi could not start (%08x)", (unsigned)error);
    kh_avatar_lan_end();
}

static void send_offer(void)
{
    SceNetCtlInfo ip_info, mask_info;
    SceNetInAddr ip = {0}, mask = {0};
    int state;
    s_ip = s_mask = 0;
    if (sceNetCtlInetGetState(&state) < 0 || state != SCE_NETCTL_STATE_CONNECTED ||
        sceNetCtlInetGetInfo(SCE_NETCTL_INFO_GET_IP_ADDRESS, &ip_info) < 0 ||
        sceNetCtlInetGetInfo(SCE_NETCTL_INFO_GET_NETMASK, &mask_info) < 0 ||
        sceNetInetPton(SCE_NET_AF_INET, ip_info.ip_address, &ip) != 1 ||
        sceNetInetPton(SCE_NET_AF_INET, mask_info.netmask, &mask) != 1 ||
        !ip.s_addr || !mask.s_addr || mask.s_addr == UINT32_MAX)
        return;
    s_ip = ip.s_addr;
    s_mask = mask.s_addr;
    const SceNetSockaddrIn broadcast = {
        .sin_len = sizeof(broadcast),
        .sin_family = SCE_NET_AF_INET,
        .sin_port = sceNetHtons(AVATAR_PORT),
        .sin_addr = { .s_addr = s_ip | ~s_mask },
    };
    sceNetSendto(s_socket, &s_offer, sizeof(s_offer), SCE_NET_MSG_DONTWAIT,
                 (const SceNetSockaddr *)&broadcast, sizeof(broadcast));
}

static int terminated(const uint8_t *text, unsigned size)
{
    for (unsigned i = 0; i < size; i += 2)
        if (!text[i] && !text[i + 1])
            return 1;
    return 0;
}

static void receive_card(AvatarPacket *packet)
{
    uint8_t *card = packet->card;
    uint8_t *id = card + CARD_MAC;
    if (memcmp(packet->signature, s_signature, sizeof(s_signature)) ||
        (id[0] & 3) != 2 || !memcmp(id, s_offer.card + CARD_MAC, 6) ||
        !terminated(card + 0x10, 0x16) || !terminated(card + 0x26, 0x38))
        return;
    for (unsigned i = 0; i < s_seen_count; i++)
        if (!memcmp(id, s_seen[i], 6))
            return;
    if (s_seen_count == PEER_LIMIT || !gWirelessMenuWork ||
        (TestContextFlagBit(0) && TestContextFlagBit(1) && TestContextFlagBit(2)) ||
        !IsPlayerCardValid(card))
        return;

    /* The original routine applies duplicate rules, assigns the slot and updates the UI. */
    const uint8_t previous_count = gWirelessMenuWork[4];
    AddReceivedPlayerCard(card);
    if (gWirelessMenuWork[4] != previous_count) {
        memcpy(s_seen[s_seen_count++], id, 6);
        LOG("avatar: received a peer card over local Wi-Fi");
    }
}

int __wrap_TickConnectState(void)
{
    if (s_active) {
        const uint64_t now = sceKernelGetProcessTimeWide();
        if (now >= s_next_offer) {
            s_next_offer = now + 1000000;
            send_offer();
        }
        for (int attempt = 0; s_ip && attempt < 4; attempt++) {
            union {
                AvatarPacket packet;
                uint8_t bytes[sizeof(AvatarPacket) + 1];
            } input;
            SceNetSockaddrIn sender;
            unsigned int size = sizeof(sender);
            int length = sceNetRecvfrom(s_socket, input.bytes, sizeof(input.bytes), SCE_NET_MSG_DONTWAIT,
                                        (SceNetSockaddr *)&sender, &size);
            if (length < 0)
                break;
            if (length == (int)sizeof(input.packet) && size >= sizeof(sender) &&
                sender.sin_family == SCE_NET_AF_INET && sender.sin_addr.s_addr != s_ip &&
                sender.sin_port == sceNetHtons(AVATAR_PORT) &&
                (sender.sin_addr.s_addr & s_mask) == (s_ip & s_mask))
                receive_card(&input.packet);
        }
    }
    return __real_TickConnectState();
}

void __wrap_FreePanelBuffers(void)
{
    kh_avatar_lan_end();
    __real_FreePanelBuffers();
}
