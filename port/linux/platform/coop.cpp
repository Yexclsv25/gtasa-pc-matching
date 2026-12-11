// Private co-op for the port: two phones, the same game, freeroam. The two
// phones can meet on the same network (UDP, host/join by address) or on a
// public MQTT broker (a shared room code, no router setup).
//
// Each game keeps running its own world. A player sends its own player ped (and
// the vehicle it drives) to the other phone about 30 times a second, and the
// other phone shows it as a ghost: a second, ordinary pedestrian with the same
// CJ model, moved by the received transform, plus a copy of the car when the
// player is driving. The clock and weather are matched when a player joins;
// traffic, pedestrians, police, missions and damage stay local to each phone.
//
// Why an ordinary CPed and not CWorld::Players[1].pPed: the game treats a second
// player slot as split-screen co-op (CGameLogic::IsCoopGameGoingOn, the 2-player
// mission opcodes, the death check on player 2). Using a mission-created
// pedestrian leaves all of that alone. While its player is in a car the ghost is
// put in the front seat and given the car's own sitting animation.
//
// This file is part of the port's platform layer, so it is compiled into the
// desktop builds too; without coop= in launcher.conf (or the environment) it
// does nothing at all.
#include "coop.h"

#include "Animation/AnimBlendAssociation.h"
#include "Animation/AnimManager.h"
#include "Animation/RpAnimBlend.h"
#include "Control/carctrl.h"
#include "Control/script.h"
#include "Core/Clock.h"
#include "Core/Pools.h"
#include "Core/Timer.h"
#include "Core/World.h"
#include "Core/player.h"
#include "ModelInfo/ModelInfo.h"
#include "ModelInfo/VehicleModelInfo.h"
#include "Peds/Ped.h"
#include "Peds/PedIntelligence.h"
#include "Peds/PedType.h"
#include "Peds/PlayerPed.h"
#include "Peds/copped.h"
#include "Peds/population.h"
#include "Renderer/Streaming.h"
#include "Renderer/weather.h"
#include "Vehicles/Vehicle.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <math.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#if !defined(MSG_NOSIGNAL)
#define MSG_NOSIGNAL 0 // macOS has SO_NOSIGPIPE instead (set in MqttStart)
#endif

namespace
{

// ---- tuning -----------------------------------------------------------------

const uint8 COOP_PROTOCOL = 2;

const int COOP_DEFAULT_PORT = 7777;
const int COOP_NAME_LENGTH = 24;
const int COOP_CHAT_LENGTH = 96;
const int COOP_PORT_RETRIES = 4; // HELLO lines queued by the UI wait for the game thread

const uint32 COOP_STATE_INTERVAL = 33;   // 30 Hz, milliseconds
const uint32 COOP_HELLO_INTERVAL = 1500; // until the host answers
const uint32 COOP_PING_INTERVAL = 1000;  // round-trip probe, milliseconds
const uint32 COOP_TIMEOUT = 6000;        // no packet at all: the peer is gone
const uint32 COOP_CHAT_LIFETIME = 12000; // a chat line stays in the overlay this long
const int COOP_CHAT_LINES = 4;           // ...and only the newest few fit
const int COOP_HUD_SIZE = 1400;

const float COOP_SNAP_DISTANCE = 45.0f; // a bigger jump is a respawn, not movement
const float COOP_INTERPOLATION = 14.0f; // per second, roughly a 70 ms lag
const float COOP_EXTRAPOLATE_MAX = 0.12f; // seconds past the newest packet the ghost may be predicted
const float COOP_MAX_SPEED = 90.0f;       // metres per second, ignores a teleport's derived speed
const float COOP_MAX_TURN = 6.0f;         // radians per second, same for a respawn's heading snap
const float COOP_JOIN_DISTANCE = 250.0f;  // farther than this, a joining player is moved to the host
const float COOP_PI = 3.14159265f;
const float COOP_TWO_PI = 6.28318531f;

// ---- the wire format ---------------------------------------------------------

enum CoopMessage
{
    COOP_MSG_HELLO = 1,
    COOP_MSG_WELCOME = 2,
    COOP_MSG_REJECT = 3,
    COOP_MSG_STATE = 4,
    COOP_MSG_CHAT = 5,
    COOP_MSG_BYE = 6,
    COOP_MSG_PING = 7,
    COOP_MSG_PONG = 8,
};

enum CoopRejectReason
{
    COOP_REJECT_VERSION = 1,
    COOP_REJECT_FULL = 2,
};

enum CoopStateFlag
{
    COOP_STATE_IN_VEHICLE = 1,
};

enum CoopAction
{
    COOP_ACTION_NONE = 0,
    COOP_ACTION_MELEE = 1,
};

#pragma pack(push, 1)

struct CoopHello
{
    uint8 type;
    uint8 version;
    uint8 playerId;
    uint8 reserved;
    uint32 nonce;
    char name[COOP_NAME_LENGTH];
};

struct CoopWelcome
{
    uint8 type;
    uint8 version;
    uint8 playerId;
    uint8 reason; // 0: accepted
    uint32 nonce;
    char name[COOP_NAME_LENGTH];
};

struct CoopReject
{
    uint8 type;
    uint8 version;
    uint8 reason;
    uint8 reserved;
};

struct CoopBye
{
    uint8 type;
    uint8 version;
    uint8 playerId;
    uint8 reserved;
};

struct CoopChat
{
    uint8 type;
    uint8 version;
    uint8 playerId;
    uint8 reserved;
    char name[COOP_NAME_LENGTH];
    char text[COOP_CHAT_LENGTH];
};

struct CoopPing
{
    uint8 type;
    uint8 version;
    uint8 playerId;
    uint8 reserved;
    uint32 nonce;
};

struct CoopState
{
    uint8 type;
    uint8 version;
    uint8 playerId;
    uint8 flags;
    uint32 sequence;
    float health;
    float armour;
    float px, py, pz;
    float vx, vy, vz;
    float heading;
    uint8 moveState;
    uint8 reserved[3];
    uint16 vehicleModel;
    uint16 reserved2;
    float vpx, vpy, vpz;
    float vvx, vvy, vvz;
    float vheading;
    // Enough of the world for the joining phone to land in the same session:
    // the host's clock, weather and the animation the player is playing.
    uint8 hour;
    uint8 minute;
    uint8 day;
    uint8 weather;
    uint8 action; // CoopAction
    uint8 actionGroup;
    uint16 actionAnim;
    float actionTime;
};

#pragma pack(pop)

union CoopPacket
{
    uint8 type;
    CoopHello hello;
    CoopWelcome welcome;
    CoopReject reject;
    CoopBye bye;
    CoopChat chat;
    CoopPing ping;
    CoopState state;
    uint8 raw[sizeof(CoopChat) > sizeof(CoopState) ? sizeof(CoopChat) : sizeof(CoopState)];
};

// ---- state ------------------------------------------------------------------

enum CoopMode
{
    COOP_OFF,
    COOP_HOST,
    COOP_JOIN,
};

struct CoopConfig
{
    CoopMode mode;
    bool online; // meet on the public MQTT broker (a room code) instead of UDP on the LAN
    char name[COOP_NAME_LENGTH];
    char address[64];
    int port;
    char room[32];
};

struct RemoteState
{
    bool valid;
    uint8 flags;
    uint32 sequence;
    uint32 time; // when the newest accepted packet arrived, for the prediction
    float health;
    float armour;
    float px, py, pz;
    float vx, vy, vz;
    float heading;
    // Movement measured from consecutive packets, in metres and radians per
    // second, smoothed so one late packet does not jerk the prediction.
    float velx, vely;
    float headingRate;
    uint8 moveState;
    uint16 vehicleModel;
    float vpx, vpy, vpz;
    float vvx, vvy, vvz;
    float vheading;
    float vvelx, vvely;
    float vheadingRate;
    uint8 hour;
    uint8 minute;
    uint8 day;
    uint8 weather;
    uint8 action;
    uint8 actionGroup;
    uint16 actionAnim;
    float actionTime;
};

struct Visual
{
    CPed *ped;
    CVehicle *vehicle;
    uint16 vehicleModel;
    bool vehicleWaiting;
    bool initialised;
    bool inVehicle;
    uint8 moveState;
    float animSpeed; // metres per second, smoothed: picks the ghost's animation
    CVector pedPos;
    float pedHeading;
    CVector vehiclePos;
    float vehicleHeading;
};

struct ChatLine
{
    char text[COOP_NAME_LENGTH + COOP_CHAT_LENGTH + 4];
    uint32 time;
};

CoopConfig s_config;
int s_socket = -1;
sockaddr_in s_peer;
bool s_hasPeer = false;
bool s_connected = false;
uint8 s_playerId = 0;
char s_peerName[COOP_NAME_LENGTH];
char s_localAddress[64];
char s_altAddress[64];
char s_status[192];
uint32 s_lastSend = 0;
uint32 s_lastHello = 0;
uint32 s_lastReceive = 0;
uint32 s_lastTick = 0;
uint32 s_sequence = 0;
uint32 s_lastPing = 0;
uint32 s_pingNonce = 0;
uint32 s_pingSent = 0;
uint32 s_rtt = 0;
bool s_joinPending = false;
uint32 s_joinDeadline = 0;
bool s_configFailed = false;

RemoteState s_remote;
Visual s_visual;

ChatLine s_chat[COOP_CHAT_LINES];
int s_chatCount = 0;
char s_chatIn[COOP_PORT_RETRIES][COOP_CHAT_LENGTH];
int s_chatInCount = 0;

char s_hud[COOP_HUD_SIZE];
pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;

// ---- small helpers ----------------------------------------------------------

uint32 NowMs()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32)((unsigned long long)ts.tv_sec * 1000ull + (unsigned long long)ts.tv_nsec / 1000000ull);
}

void CopyText(char *out, const char *text, int size)
{
    size_t length;
    int i;

    if (size <= 0)
        return;
    if (!text)
        text = "";
    length = strlen(text);
    if (length >= (size_t)size)
        length = (size_t)size - 1;
    memcpy(out, text, length);
    out[length] = 0;

    // The launcher's fields and the keyboard can put a line break in; the
    // protocol and the ini lines are one line each.
    for (i = 0; out[i]; i++)
        if (out[i] == '\n' || out[i] == '\r' || out[i] == '\t')
            out[i] = ' ';
}

bool SameAddress(const sockaddr_in &a, const sockaddr_in &b)
{
    return a.sin_addr.s_addr == b.sin_addr.s_addr && a.sin_port == b.sin_port;
}

bool ValidPort(int port)
{
    return port > 0 && port < 65536;
}

// ---- the HUD ----------------------------------------------------------------

void SetStatus(const char *text)
{
    CopyText(s_status, text, sizeof(s_status));
}

void BuildHud(uint32 now)
{
    char text[COOP_HUD_SIZE];
    int used;
    int i;

    used = snprintf(text, sizeof(text), "%s", s_status);
    if (used < 0)
        used = 0;
    if (used > (int)sizeof(text) - 1)
        used = sizeof(text) - 1;

    for (i = 0; i < s_chatCount; i++) {
        int index = (s_chatCount - 1 - i + COOP_CHAT_LINES) % COOP_CHAT_LINES;
        if (now - s_chat[index].time > COOP_CHAT_LIFETIME)
            continue;
        used += snprintf(text + used, sizeof(text) - used, "\n%s", s_chat[index].text);
        if (used >= (int)sizeof(text) - 1)
            break;
    }

    // The other player's round trip and distance: enough to tell a slow relay
    // from a game that stutters on its own.
    if (s_connected && s_remote.valid && s_rtt != 0 && used < (int)sizeof(text) - 1) {
        CPed *local = CWorld::Players[0].pPed;
        if (local) {
            float dx = local->GetPosition().x - s_remote.px;
            float dy = local->GetPosition().y - s_remote.py;
            int distance = (int)sqrtf(dx * dx + dy * dy);
            used += snprintf(text + used, sizeof(text) - used, "\nnet %u ms | %d m", s_rtt, distance);
        } else {
            used += snprintf(text + used, sizeof(text) - used, "\nnet %u ms", s_rtt);
        }
        if (used < 0)
            used = 0;
    }

    pthread_mutex_lock(&s_lock);
    memcpy(s_hud, text, sizeof(s_hud));
    s_hud[sizeof(s_hud) - 1] = 0;
    pthread_mutex_unlock(&s_lock);
}

void AddChatLine(const char *name, const char *text, uint32 now)
{
    ChatLine line;
    int index;

    snprintf(line.text, sizeof(line.text), "%s: %s", name && *name ? name : "Player", text && *text ? text : "");
    line.text[sizeof(line.text) - 1] = 0;
    line.time = now;

    index = s_chatCount % COOP_CHAT_LINES;
    s_chat[index] = line;
    if (s_chatCount < COOP_CHAT_LINES)
        s_chatCount++;
}

// ---- the online room's transport (MQTT) -------------------------------------
//
// There is no game server. The two phones meet on a public MQTT broker: each
// publishes its protocol packets to a topic named after a shared room code and
// subscribes to the same topic, so the broker relays them. QoS 0 suits the
// small, frequent packets, and the broker keeps no game state.
//
// The broker is free and public, meant for testing: anyone who knows the room
// code can see the room (packets are not encrypted), and its latency is the
// distance to the broker. A Tailscale address or a forwarded port stays the
// lower-latency, private option.
const char *COOP_DEFAULT_BROKER = "broker.hivemq.com";
const int COOP_BROKER_PORT = 1883;

enum MqttState
{
    MQTT_OFF,
    MQTT_CONNECTING,
    MQTT_WAIT_CONNACK,
    MQTT_READY,
};

int s_mqttSocket = -1;
int s_mqttState = MQTT_OFF;
sockaddr_in s_mqttServer;
bool s_mqttResolved = false;
char s_mqttClientId[32];
char s_mqttTopic[64];
char s_mqttStatus[64];
uint8 s_mqttIn[8192];
int s_mqttInLength = 0;
uint32 s_mqttLastSend = 0;
uint32 s_mqttLastAttempt = 0;
uint32 s_mqttAttemptStart = 0;

// ReceivePackets' per-packet handling, shared by the LAN and the broker.
void DispatchPacket(CoopPacket &packet, ssize_t length, const sockaddr_in *from, uint32 now);

bool MqttReady()
{
    return s_mqttState == MQTT_READY;
}

int MqttEncodeLength(uint8 *out, int length)
{
    int count = 0;

    do {
        uint8 digit = (uint8)(length % 128);
        length /= 128;
        if (length)
            digit |= 0x80;
        out[count++] = digit;
    } while (length);
    return count;
}

void MqttClose(const char *status)
{
    if (s_mqttSocket >= 0)
        close(s_mqttSocket);
    s_mqttSocket = -1;
    s_mqttState = MQTT_OFF;
    s_mqttInLength = 0;
    if (status)
        CopyText(s_mqttStatus, status, sizeof(s_mqttStatus));
}

bool MqttWrite(const uint8 *data, int length)
{
    int sent = 0;

    while (sent < length) {
        ssize_t count = send(s_mqttSocket, data + sent, (size_t)(length - sent), MSG_NOSIGNAL);
        if (count > 0) {
            sent += (int)count;
            continue;
        }
        if (count < 0 && errno == EINTR)
            continue;
        return false;
    }
    s_mqttLastSend = NowMs();
    return true;
}

bool MqttSendConnect()
{
    uint8 packet[128];
    int pos = 0;
    int nameLength = (int)strlen(s_mqttClientId);
    int remaining = 10 + 2 + nameLength;

    packet[pos++] = 0x10; // CONNECT
    pos += MqttEncodeLength(packet + pos, remaining);
    packet[pos++] = 0;
    packet[pos++] = 4;
    memcpy(packet + pos, "MQTT", 4);
    pos += 4;
    packet[pos++] = 4;    // 3.1.1
    packet[pos++] = 0x02; // clean session
    packet[pos++] = 0;
    packet[pos++] = 60;   // keepalive, seconds
    packet[pos++] = (uint8)(nameLength >> 8);
    packet[pos++] = (uint8)(nameLength & 0xFF);
    memcpy(packet + pos, s_mqttClientId, nameLength);
    pos += nameLength;
    return MqttWrite(packet, pos);
}

bool MqttSendSubscribe()
{
    uint8 packet[128];
    int pos = 0;
    int topicLength = (int)strlen(s_mqttTopic);
    int remaining = 2 + 2 + topicLength + 1;

    packet[pos++] = 0x82; // SUBSCRIBE
    pos += MqttEncodeLength(packet + pos, remaining);
    packet[pos++] = 0;
    packet[pos++] = 1; // packet id
    packet[pos++] = (uint8)(topicLength >> 8);
    packet[pos++] = (uint8)(topicLength & 0xFF);
    memcpy(packet + pos, s_mqttTopic, topicLength);
    pos += topicLength;
    packet[pos++] = 0; // QoS 0
    return MqttWrite(packet, pos);
}

bool MqttPublish(const void *payload, int length)
{
    uint8 packet[512];
    uint8 header[5];
    int headerLength;
    int pos = 0;
    int topicLength = (int)strlen(s_mqttTopic);
    int remaining = 2 + topicLength + length;

    if (s_mqttSocket < 0 || s_mqttState != MQTT_READY)
        return false;
    if (remaining >= (int)sizeof(packet))
        return false; // the protocol's packets are about 200 bytes; more is a bug

    packet[pos++] = 0x30; // PUBLISH, QoS 0
    headerLength = MqttEncodeLength(header, remaining);
    memcpy(packet + pos, header, headerLength);
    pos += headerLength;
    packet[pos++] = (uint8)(topicLength >> 8);
    packet[pos++] = (uint8)(topicLength & 0xFF);
    memcpy(packet + pos, s_mqttTopic, topicLength);
    pos += topicLength;
    memcpy(packet + pos, payload, length);
    pos += length;
    return MqttWrite(packet, pos);
}

void MqttParse(uint32 now)
{
    int offset = 0;

    while (s_mqttInLength - offset >= 2) {
        uint32 remaining = 0;
        uint32 multiplier = 1;
        int pos = offset + 1;
        int digits = 0;
        uint8 digit = 0;
        uint8 type;

        do {
            if (pos >= s_mqttInLength) {
                if (offset > 0) {
                    memmove(s_mqttIn, s_mqttIn + offset, s_mqttInLength - offset);
                    s_mqttInLength -= offset;
                }
                return;
            }
            digit = s_mqttIn[pos++];
            remaining += (digit & 127) * multiplier;
            multiplier *= 128;
            digits++;
        } while ((digit & 128) && digits < 4);
        if (digits == 4 && (digit & 128)) {
            s_mqttInLength = 0; // no valid length: drop the stream and reconnect
            MqttClose("CO-OP ONLINE: the service sent garbage, retrying");
            return;
        }
        if ((uint32)(s_mqttInLength - pos) < remaining)
            break;

        type = s_mqttIn[offset] >> 4;
        if (type == 2 && s_mqttState == MQTT_WAIT_CONNACK && remaining >= 2) {
            if (s_mqttIn[pos + 1] == 0) {
                if (!MqttSendSubscribe()) {
                    MqttClose("CO-OP ONLINE: service unavailable, retrying");
                    return;
                }
                s_mqttState = MQTT_READY;
                CopyText(s_mqttStatus, "connected", sizeof(s_mqttStatus));
            } else {
                MqttClose("CO-OP ONLINE: the service refused the connection");
                return;
            }
        } else if (type == 3 && remaining >= 2) {
            int topicLength = (s_mqttIn[pos] << 8) | s_mqttIn[pos + 1];
            if (remaining >= (uint32)(2 + topicLength) && s_mqttInLength - pos >= 2 + topicLength) {
                CoopPacket packet;
                int payloadLength = (int)remaining - 2 - topicLength;

                memset(&packet, 0, sizeof(packet));
                if (payloadLength >= 2 && payloadLength <= (int)sizeof(packet)) {
                    memcpy(&packet, s_mqttIn + pos + 2 + topicLength, (size_t)payloadLength);
                    DispatchPacket(packet, payloadLength, NULL, now);
                }
            }
        }
        // CONNACK/SUBACK/PINGRESP and anything else need no handling.
        offset = pos + (int)remaining;
    }

    if (offset > 0) {
        memmove(s_mqttIn, s_mqttIn + offset, s_mqttInLength - offset);
        s_mqttInLength -= offset;
    }
}

void MqttRead(uint32 now)
{
    int guard;

    for (guard = 0; guard < 8; guard++) {
        uint8 buffer[2048];
        ssize_t count = recv(s_mqttSocket, buffer, sizeof(buffer), 0);

        if (count > 0) {
            if (s_mqttInLength + (int)count > (int)sizeof(s_mqttIn))
                s_mqttInLength = 0;
            if ((int)count > (int)sizeof(s_mqttIn) - s_mqttInLength)
                count = (ssize_t)(sizeof(s_mqttIn) - s_mqttInLength);
            memcpy(s_mqttIn + s_mqttInLength, buffer, (size_t)count);
            s_mqttInLength += (int)count;
            continue;
        }
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
            break;
        MqttClose("CO-OP ONLINE: lost the service, retrying");
        return;
    }
    MqttParse(now);
}

void MqttStart(uint32 now)
{
    int flags;
    int result;

    s_mqttLastAttempt = now;
    s_mqttAttemptStart = now;
    s_mqttInLength = 0;
    if (!s_mqttResolved) {
        CopyText(s_mqttStatus, "cannot find the service", sizeof(s_mqttStatus));
        return;
    }

    s_mqttSocket = socket(AF_INET, SOCK_STREAM, 0);
    if (s_mqttSocket < 0) {
        CopyText(s_mqttStatus, "cannot open a connection", sizeof(s_mqttStatus));
        return;
    }
    flags = fcntl(s_mqttSocket, F_GETFL, 0);
    fcntl(s_mqttSocket, F_SETFL, flags | O_NONBLOCK);

#if defined(SO_NOSIGPIPE)
    {
        int noSigPipe = 1;
        setsockopt(s_mqttSocket, SOL_SOCKET, SO_NOSIGPIPE, &noSigPipe, sizeof(noSigPipe));
    }
#endif

    result = connect(s_mqttSocket, (sockaddr *)&s_mqttServer, sizeof(s_mqttServer));
    if (result == 0 || errno == EINPROGRESS) {
        s_mqttState = MQTT_CONNECTING;
        CopyText(s_mqttStatus, "connecting", sizeof(s_mqttStatus));
        return;
    }
    MqttClose("CO-OP ONLINE: service unavailable, retrying");
}

void MqttTick(uint32 now)
{
    if (s_mqttState == MQTT_OFF) {
        if (now - s_mqttLastAttempt >= 5000)
            MqttStart(now);
        return;
    }

    if (s_mqttState == MQTT_CONNECTING) {
        fd_set writable;
        struct timeval timeout;
        int error = 0;
        socklen_t errorLength = sizeof(error);

        FD_ZERO(&writable);
        FD_SET(s_mqttSocket, &writable);
        timeout.tv_sec = 0;
        timeout.tv_usec = 0;
        if (select(s_mqttSocket + 1, NULL, &writable, NULL, &timeout) <= 0) {
            if (now - s_mqttAttemptStart > 8000)
                MqttClose("CO-OP ONLINE: service unavailable, retrying");
            return;
        }
        getsockopt(s_mqttSocket, SOL_SOCKET, SO_ERROR, &error, &errorLength);
        if (error != 0) {
            MqttClose("CO-OP ONLINE: service unavailable, retrying");
            return;
        }
        if (!MqttSendConnect()) {
            MqttClose("CO-OP ONLINE: service unavailable, retrying");
            return;
        }
        s_mqttState = MQTT_WAIT_CONNACK;
        s_mqttAttemptStart = now;
        return;
    }

    if (s_mqttState == MQTT_WAIT_CONNACK) {
        MqttRead(now);
        if (s_mqttState == MQTT_WAIT_CONNACK && now - s_mqttAttemptStart > 8000)
            MqttClose("CO-OP ONLINE: the service did not answer, retrying");
        return;
    }

    MqttRead(now);
    if (s_mqttState == MQTT_READY && now - s_mqttLastSend > 30000) {
        uint8 ping[2] = {0xC0, 0x00};

        if (!MqttWrite(ping, 2))
            MqttClose("CO-OP ONLINE: lost the service, retrying");
    }
}

// ---- the socket -------------------------------------------------------------

// The host's own address, to put in the overlay. The phone can have more than
// one useful one: the Wi-Fi address for a player on the same router, and a
// VPN's (Tailscale and the like give a 100.64.0.0/10 address) for a player
// anywhere on the internet. Both are reported; the caller shows the second as
// an alternative when they differ.
void FindLocalAddress(char *out, int size, char *alt, int altSize)
{
    struct ifaddrs *list = NULL;
    struct ifaddrs *entry;
    char fallback[64];
    char over[64];

    out[0] = 0;
    alt[0] = 0;
    fallback[0] = 0;
    over[0] = 0;
    if (getifaddrs(&list) != 0)
        return;

    for (entry = list; entry; entry = entry->ifa_next) {
        sockaddr_in *address;
        char text[64];
        uint32 hostAddress;

        if (!entry->ifa_addr || entry->ifa_addr->sa_family != AF_INET)
            continue;
        if ((entry->ifa_flags & IFF_UP) == 0 || (entry->ifa_flags & IFF_LOOPBACK))
            continue;
        address = (sockaddr_in *)entry->ifa_addr;
        if (!inet_ntop(AF_INET, &address->sin_addr, text, sizeof(text)))
            continue;

        // Tailscale's 100.64.0.0/10 (the address a tailnet gives a device):
        // this one reaches the phone from any network.
        hostAddress = ntohl(address->sin_addr.s_addr);
        if ((hostAddress & 0xFFC00000u) == 0x64400000u && !over[0])
            CopyText(over, text, sizeof(over));

        // Wi-Fi first: the other phone is on the same network. Mobile data
        // addresses stay as a last resort, for a host that shares its hotspot.
        if (!fallback[0])
            CopyText(fallback, text, sizeof(fallback));
        if (strncmp(entry->ifa_name, "wlan", 4) == 0 || strncmp(entry->ifa_name, "ap", 2) == 0 ||
            strncmp(entry->ifa_name, "swlan", 5) == 0) {
            CopyText(out, text, size);
            if (over[0] && strcmp(over, out) != 0)
                CopyText(alt, over, altSize);
            freeifaddrs(list);
            return;
        }
    }
    freeifaddrs(list);
    if (!out[0])
        CopyText(out, fallback, size);
    if (over[0] && strcmp(over, out) != 0)
        CopyText(alt, over, altSize);
}

// ---- the online room's setup ------------------------------------------------

void GenerateRoom(char *out, int size)
{
    static const char alphabet[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
    int i;

    if (size < 7) {
        out[0] = 0;
        return;
    }
    for (i = 0; i < 6; i++)
        out[i] = alphabet[rand() % (int)(sizeof(alphabet) - 1)];
    out[6] = 0;
}

// Room codes are typed on two phones: upper case, letters, digits, '-' and '_'.
void SanitiseRoom(char *room)
{
    int i;
    int length = 0;

    for (i = 0; room[i]; i++) {
        char c = room[i];

        if (c >= 'a' && c <= 'z')
            c = (char)(c - 'a' + 'A');
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_')
            room[length++] = c;
        if (length >= 24)
            break;
    }
    room[length] = 0;
    if (length < 3)
        room[0] = 0;
}

bool OpenOnline()
{
    const char *broker = getenv("GTASA_PORT_COOP_BROKER");
    struct addrinfo hints;
    struct addrinfo *found = NULL;
    char portText[8];

    if (!broker || !*broker)
        broker = COOP_DEFAULT_BROKER;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(portText, sizeof(portText), "%d", COOP_BROKER_PORT);
    if (getaddrinfo(broker, portText, &hints, &found) != 0 || found == NULL) {
        if (found)
            freeaddrinfo(found);
        SetStatus("CO-OP ONLINE: cannot find the service");
        return false;
    }
    memcpy(&s_mqttServer, found->ai_addr, sizeof(sockaddr_in));
    freeaddrinfo(found);
    s_mqttResolved = true;

    snprintf(s_mqttClientId, sizeof(s_mqttClientId), "gtasa-%08x%04x", (unsigned)rand(), (unsigned)getpid());
    snprintf(s_mqttTopic, sizeof(s_mqttTopic), "gtasa/coop/v2/%s", s_config.room);
    CopyText(s_mqttStatus, "connecting", sizeof(s_mqttStatus));
    s_mqttState = MQTT_OFF;
    MqttStart(NowMs());
    return true;
}

bool OpenSocket()
{    sockaddr_in local;
    int flags;

    s_socket = socket(AF_INET, SOCK_DGRAM, 0);
    if (s_socket < 0) {
        SetStatus("CO-OP: cannot open a UDP socket");
        return false;
    }

    flags = fcntl(s_socket, F_GETFL, 0);
    fcntl(s_socket, F_SETFL, flags | O_NONBLOCK);

    if (s_config.mode == COOP_HOST) {
        int reuse = 1;
        setsockopt(s_socket, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

        memset(&local, 0, sizeof(local));
        local.sin_family = AF_INET;
        local.sin_addr.s_addr = htonl(INADDR_ANY);
        local.sin_port = htons((uint16)s_config.port);
        if (bind(s_socket, (sockaddr *)&local, sizeof(local)) != 0) {
            close(s_socket);
            s_socket = -1;
            SetStatus("CO-OP: port busy (host another port?)");
            return false;
        }
    } else {
        struct addrinfo hints;
        struct addrinfo *found = NULL;

        memset(&s_peer, 0, sizeof(s_peer));
        s_peer.sin_family = AF_INET;
        s_peer.sin_port = htons((uint16)s_config.port);

        // A literal IPv4 address or a name. Names make play over the internet
        // possible without an IP: a Tailscale MagicDNS name, a DDNS name, or
        // a VPN's name. Only IPv4 is used (the protocol's addresses are).
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_DGRAM;
        if (getaddrinfo(s_config.address, NULL, &hints, &found) != 0 || found == NULL) {
            if (found)
                freeaddrinfo(found);
            close(s_socket);
            s_socket = -1;
            SetStatus("CO-OP: cannot find the host address");
            return false;
        }
        s_peer.sin_addr = ((sockaddr_in *)found->ai_addr)->sin_addr;
        freeaddrinfo(found);
        s_hasPeer = true;
    }

    return true;
}

void SendTo(const void *data, int length)
{
    if (s_config.online) {
        // The broker is the relay: the room code is the address.
        MqttPublish(data, length);
        return;
    }
    if (s_socket < 0 || !s_hasPeer)
        return;
    sendto(s_socket, data, (size_t)length, 0, (sockaddr *)&s_peer, sizeof(s_peer));
}

void SendReject(const sockaddr_in *to, uint8 reason)
{
    CoopReject packet;
    memset(&packet, 0, sizeof(packet));
    packet.type = COOP_MSG_REJECT;
    packet.version = COOP_PROTOCOL;
    packet.reason = reason;
    if (s_config.online)
        return; // one peer per room, and a reject would reach that peer too
    if (!to)
        return;
    sendto(s_socket, &packet, sizeof(packet), 0, (const sockaddr *)to, sizeof(*to));
}

// ---- the ghost's game objects ----------------------------------------------

void DespawnPed()
{
    if (s_visual.ped) {
        if (CPools::GetPedPool().IsValidPtr(s_visual.ped))
            CPopulation::RemovePed(s_visual.ped);
        s_visual.ped = NULL;
    }
}

void DespawnVehicle()
{
    if (s_visual.vehicle) {
        CPed *local = CWorld::Players[0].pPed;
        // Never delete a car with the local player still in it: the freed
        // vehicle would leave the player pointing at nothing. The door lock
        // makes this almost impossible, but put them out first if it happens.
        if (local && local->m_pMyVehicle == s_visual.vehicle) {
            if (s_visual.vehicle->pDriver == local)
                s_visual.vehicle->RemoveDriver(false);
            else
                s_visual.vehicle->RemovePassenger(local);
        }
        if (CPools::GetVehiclePool().IsValidPtr(s_visual.vehicle)) {
            CWorld::Remove(s_visual.vehicle);
            delete s_visual.vehicle;
        }
        s_visual.vehicle = NULL;
    }
    s_visual.vehicleWaiting = false;
}

void DespawnVisual()
{
    DespawnPed();
    DespawnVehicle();
    s_visual.vehicleModel = 0;
    s_visual.initialised = false;
    s_visual.moveState = 255;
    s_visual.animSpeed = 0.0f;
    s_visual.inVehicle = false;
}

bool SpawnPed()
{
    CPed *ped;
    CBaseModelInfo *modelInfo;

    if (CWorld::Players[0].pPed == NULL)
        return false;

    // CPopulation::AddPed assumes the model is already streamed; the local
    // player's model (0, CJ) is loaded whenever its ped exists, but check.
    modelInfo = CModelInfo::GetModelInfo(0);
    if (modelInfo == NULL || modelInfo->GetRwObject() == NULL)
        return false;

    ped = CPopulation::AddPed(PEDTYPE_CIVMALE, 0, s_remote.px != 0.0f || s_remote.py != 0.0f
                                                          ? CVector(s_remote.px, s_remote.py, s_remote.pz)
                                                          : CWorld::Players[0].pPed->GetPosition(),
                              false);
    if (ped == NULL)
        return false;

    // A mission character is not removed by the population streaming, and the
    // player decision maker leaves it calm: the ghost only follows the network.
    ped->SetCharCreatedBy(MISSION_CHAR);
    ped->GetPedIntelligence()->SetPedDecisionMakerType(CDecisionMakerTypes::PLAYER_DECISION_MAKER);
    ped->m_nPhysicalFlags.bNotDamagedByBullets = true;
    ped->m_nPhysicalFlags.bNotDamagedByFlames = true;
    ped->m_nPhysicalFlags.bNotDamagedByCollisions = true;
    ped->m_nPhysicalFlags.bNotDamagedByMelee = true;
    ped->m_nHealth = 100.0f;
    ped->m_nArmour = 0.0f;

    s_visual.ped = ped;
    s_visual.moveState = 255;
    s_visual.animSpeed = 0.0f;
    return true;
}

bool SpawnVehicle(uint16 model)
{
    CVehicle *vehicle;

    if (CModelInfo::IsVehicleModelType(model) < 0)
        return false;

    vehicle = CCarCtrl::GetNewVehicleDependingOnCarModel((int32)model, MISSION_VEHICLE);
    if (vehicle == NULL)
        return false;

    vehicle->SetStatus(STATUS_ABANDONED);
    vehicle->m_nVehicleFlags.bCanBeDamaged = false;
    vehicle->m_nVehicleFlags.bEngineOn = true;
    // The local player must not steal the other player's car: it is only a
    // remote copy and would be dragged around by the network afterwards. Both
    // flags matter: bIsLocked keeps the AI away, the door lock state is what
    // stops the player's own enter-car task.
    vehicle->m_nVehicleFlags.bIsLocked = true;
    vehicle->SetCarDoorLocks(CARLOCK_LOCKED);
    vehicle->m_nPhysicalFlags.bNotDamagedByBullets = true;
    vehicle->m_nPhysicalFlags.bNotDamagedByFlames = true;
    vehicle->m_nPhysicalFlags.bNotDamagedByCollisions = true;
    vehicle->m_nPhysicalFlags.bNotDamagedByMelee = true;
    vehicle->SetPosition(s_visual.vehiclePos);
    vehicle->SetHeading(s_visual.vehicleHeading);
    CWorld::Add(vehicle);

    s_visual.vehicle = vehicle;
    s_visual.vehicleModel = model;
    s_visual.vehicleWaiting = false;
    return true;
}

float NormaliseAngle(float angle)
{
    while (angle > COOP_PI)
        angle -= COOP_TWO_PI;
    while (angle < -COOP_PI)
        angle += COOP_TWO_PI;
    return angle;
}

void MoveTowards(CVector &current, const CVector &target, float factor)
{
    current.x += (target.x - current.x) * factor;
    current.y += (target.y - current.y) * factor;
    current.z += (target.z - current.z) * factor;
}

// The animation an ordinary driver of this car plays. Mirrors the choice the
// game's own car-entry code makes for a driver.
void DriverAnimation(CVehicle *vehicle, AssocGroupId &group, AnimationId &animId)
{
    group = ANIM_STD_PED;
    animId = ANIM_STD_CAR_SIT;

    if (vehicle->GetRideAnimData()) {
        group = vehicle->GetRideAnimData()->m_animGroup;
        animId = ANIM_BIKE_RIDE;
    } else if (vehicle->GetBaseVehicleType() == VEHICLE_TYPE_BOAT) {
        if (vehicle->pHandling->mFlags & MF_SIT_IN_BOAT)
            animId = ANIM_STD_CAR_SIT;
        else
            animId = ANIM_STD_BOAT_DRIVE;
    } else if (vehicle->m_nVehicleFlags.bLowVehicle) {
        animId = ANIM_STD_CAR_SIT_LO;
    }
}

bool AnimationGroupLoaded(int group)
{
    CAnimBlock *block;

    if (group < 0 || group >= NUM_ANIM_ASSOC_DEFINITIONS)
        return false;
    block = CAnimManager::GetAnimationBlock(CAnimManager::GetAnimBlockName((AssocGroupId)group));
    return block != NULL && block->m_loaded;
}

// Pose the ghost with one full-body animation, right now, after the world has
// processed it. Everything else non-partial is switched off, so the game's own
// "stand still" animation cannot win the blend.
void ForceAnimation(CPed *ped, AssocGroupId group, AnimationId animId, float time, float speed)
{
    RpClump *clump;
    CAnimBlendAssociation *anim = NULL;
    CAnimBlendAssociation *other;

    if (ped == NULL || ped->m_pRwObject == NULL)
        return;
    clump = (RpClump *)ped->m_pRwObject;

    other = RpAnimBlendClumpGetFirstAssociation(clump);
    while (other) {
        if (other->GetAnimId() == (int)animId && other->GetAnimGrp() == (int)group)
            anim = other;
        other = RpAnimBlendGetNextAssociation(other);
    }
    if (anim == NULL)
        anim = CAnimManager::BlendAnimation(clump, group, animId, 1000.0f);
    if (anim == NULL)
        return;

    anim->SetFlag(ABA_FLAG_ISPLAYING);
    anim->SetBlend(1.0f, 0.0f);
    anim->SetSpeed(speed);
    // The sender's playback position is the truth; only correct a real drift,
    // so the animation keeps running smoothly between packets.
    if (time >= 0.0f && fabsf(anim->GetCurrentTime() - time) > 0.12f)
        anim->SetCurrentTime(time);

    other = RpAnimBlendClumpGetFirstAssociation(clump);
    while (other) {
        if (other != anim && !other->IsFlagSet(ABA_FLAG_ISPARTIAL))
            other->SetBlend(0.0f, 0.0f);
        other = RpAnimBlendGetNextAssociation(other);
    }

    // CWorld::Process poses every ped before it runs ProcessControl, so an
    // animation chosen above would only reach the skeleton on the next frame.
    // A zero time step applies the current keyframes without advancing them.
    RpAnimBlendClumpUpdateAnimations(clump, 0.0f, true);
}

void PlayMeleeAnimation(CPed *ped, uint8 packetGroup, uint16 packetAnim, float time)
{
    int group = packetGroup;
    AnimationId animId = (AnimationId)packetAnim;

    if (animId < ANIM_MELEE_ATTACK_1 || animId > ANIM_MELEE_IDLE)
        return;

    // A trained fighting style is a separate animation block. If the receiving
    // phone has not streamed it, play the same move from the default style
    // instead (the animation ids are shared by all melee groups).
    if (group < ANIM_MELEE_UNARMED_1 || group > ANIM_MELEE_KICK_STD)
        group = ANIM_MELEE_UNARMED_1;
    if (!AnimationGroupLoaded(group)) {
        const char *blockName = CAnimManager::GetAnimBlockName((AssocGroupId)group);
        int blockIndex = CAnimManager::GetAnimationBlockIndex(blockName);
        if (blockIndex >= 0)
            CStreaming::RequestAnimations(blockIndex, STRFLAG_FORCE_LOAD);
        group = ANIM_MELEE_UNARMED_1;
    }

    ForceAnimation(ped, (AssocGroupId)group, animId, time, 1.0f);
}

void ApplyVisual(uint32 now)
{
    bool inVehicle;
    CVector pedTarget;
    CVector vehicleTarget;
    CVector previousPedPos;
    float pedHeadingTarget;
    float vehicleHeadingTarget;
    float ahead;
    float dt;
    float factor;
    float speed;
    uint32 age;
    bool snap;

    if (!s_connected || !s_remote.valid) {
        DespawnVisual();
        return;
    }

    // Nothing to show until the player's own game has spawned its player.
    if (CWorld::Players[0].pPed == NULL)
        return;

    if (!s_visual.ped && !SpawnPed())
        return;

    inVehicle = (s_remote.flags & COOP_STATE_IN_VEHICLE) != 0;
    if (inVehicle != s_visual.inVehicle) {
        // Entering or leaving a car changes what the movement means: the car's
        // speed must not become the pedestrian's first step.
        s_visual.inVehicle = inVehicle;
        s_visual.animSpeed = 0.0f;
    }

    // Predict where the other player is now from the newest packet and the
    // speed it was moving at. At 30 Hz that is only a few centimetres, and it
    // keeps the ghost moving evenly when a packet is late or lost.
    age = s_remote.time != 0 ? now - s_remote.time : 0;
    ahead = age / 1000.0f;
    if (ahead < 0.0f)
        ahead = 0.0f;
    if (ahead > COOP_EXTRAPOLATE_MAX)
        ahead = COOP_EXTRAPOLATE_MAX;

    pedTarget = CVector(s_remote.px + s_remote.velx * ahead, s_remote.py + s_remote.vely * ahead, s_remote.pz);
    vehicleTarget =
        CVector(s_remote.vpx + s_remote.vvelx * ahead, s_remote.vpy + s_remote.vvely * ahead, s_remote.vpz);
    pedHeadingTarget = s_remote.heading + s_remote.headingRate * ahead;
    vehicleHeadingTarget = s_remote.vheading + s_remote.vheadingRate * ahead;

    dt = (now - s_lastTick) / 1000.0f;
    if (dt < 0.0f || dt > 0.25f)
        dt = 0.016f;
    factor = 1.0f - expf(-COOP_INTERPOLATION * dt);
    if (factor < 0.0f)
        factor = 0.0f;
    if (factor > 1.0f)
        factor = 1.0f;

    snap = !s_visual.initialised ||
           (s_visual.pedPos - pedTarget).Magnitude() > COOP_SNAP_DISTANCE ||
           (inVehicle && (s_visual.vehiclePos - vehicleTarget).Magnitude() > COOP_SNAP_DISTANCE);

    previousPedPos = s_visual.pedPos;
    if (snap) {
        s_visual.pedPos = pedTarget;
        s_visual.pedHeading = NormaliseAngle(pedHeadingTarget);
        s_visual.vehiclePos = vehicleTarget;
        s_visual.vehicleHeading = NormaliseAngle(vehicleHeadingTarget);
        s_visual.initialised = true;
        s_visual.moveState = 255;
    } else {
        MoveTowards(s_visual.pedPos, pedTarget, factor);
        MoveTowards(s_visual.vehiclePos, vehicleTarget, factor);
        s_visual.pedHeading += NormaliseAngle(pedHeadingTarget - s_visual.pedHeading) * factor;
        s_visual.vehicleHeading += NormaliseAngle(vehicleHeadingTarget - s_visual.vehicleHeading) * factor;
    }

    // How fast the ghost is actually sliding, smoothed over a few frames. The
    // animation follows this and not the sender's move state: the ped is a
    // mission pedestrian with no AI task, so nothing keeps its move state set,
    // and the interpolated movement is what the player sees anyway.
    speed = 0.0f;
    if (!snap && dt > 0.001f) {
        speed = (s_visual.pedPos - previousPedPos).Magnitude2D() / dt;
        if (!(speed > 0.0f) || speed > 30.0f) // not a number, or a teleport
            speed = 0.0f;
    }
    s_visual.animSpeed += (speed - s_visual.animSpeed) * (dt * 8.0f > 1.0f ? 1.0f : dt * 8.0f);

    // The car copy first: the pedestrian's seat position is in the car's frame.
    // Its model streams like any other car; until it arrives the pedestrian
    // stays visible where it was last on foot.
    if (inVehicle) {
        uint16 model = s_remote.vehicleModel;

        if (s_visual.vehicle && !CPools::GetVehiclePool().IsValidPtr(s_visual.vehicle)) {
            s_visual.vehicle = NULL;
            s_visual.vehicleWaiting = false;
            s_visual.vehicleModel = 0;
        }
        if (s_visual.vehicle && s_visual.vehicleModel != model) {
            DespawnVehicle();
            s_visual.vehicleModel = 0;
        }
        if (!s_visual.vehicle && model != 0 && s_visual.vehicleModel != model) {
            // Reject a ped or a trailer before GetNewVehicleDependingOnCarModel
            // walks its model info.
            if (CModelInfo::IsVehicleModelType(model) >= 0 && CModelInfo::IsVehicleModelType(model) != VEHICLE_TYPE_TRAILER) {
                s_visual.vehicleModel = model;
                s_visual.vehicleWaiting = true;
                CStreaming::RequestModel(model, STRFLAG_FORCE_LOAD);
            }
        }
        if (!s_visual.vehicle && s_visual.vehicleWaiting && s_visual.vehicleModel != 0 &&
            CStreaming::HasModelLoaded(s_visual.vehicleModel)) {
            SpawnVehicle(s_visual.vehicleModel);
        }

        if (s_visual.vehicle) {
            CVehicle *vehicle = s_visual.vehicle;
            // As with CPed::Teleport: Remove/Add keeps the sector lists right.
            CWorld::Remove(vehicle);
            vehicle->SetPosition(s_visual.vehiclePos);
            vehicle->SetHeading(s_visual.vehicleHeading);
            CWorld::Add(vehicle);
            vehicle->SetMoveSpeed(0.0f, 0.0f, 0.0f);
            vehicle->SetTurnSpeed(0.0f, 0.0f, 0.0f);
            vehicle->UpdateRwMatrix();
            vehicle->UpdateRwFrame();
        } else if (s_visual.vehicleWaiting) {
            CStreaming::RequestModel(s_visual.vehicleModel, STRFLAG_FORCE_LOAD);
        }
    } else {
        DespawnVehicle();
        s_visual.vehicleModel = 0;
    }

    // The pedestrian. It follows the network on foot and rides in the car copy
    // while its player drives.
    if (s_visual.ped) {
        CPed *ped = s_visual.ped;
        CVector pedPlace;
        float pedHeadingNow;
        bool seated = inVehicle && s_visual.vehicle != NULL;

        // Another system can delete a mission entity (script cleanup, the game
        // loading a save). A freed pointer must not be read.
        if (!CPools::GetPedPool().IsValidPtr(ped)) {
            s_visual.ped = NULL;
            s_visual.initialised = false;
            return;
        }

        if (ped->GetPedState() == PED_DIE || ped->GetPedState() == PED_DEAD || ped->m_nFlags.bRemoveFromWorld) {
            DespawnPed();
            s_visual.initialised = false;
            return;
        }

        pedPlace = s_visual.pedPos;
        pedHeadingNow = s_visual.pedHeading;

        if (seated) {
            CVehicleModelInfo *modelInfo =
                (CVehicleModelInfo *)CModelInfo::GetModelInfo(s_visual.vehicle->GetModelIndex());
            if (modelInfo) {
                CVector seat = modelInfo->GetFrontSeatPosn();
                int32 base = s_visual.vehicle->GetBaseVehicleType();
                CMatrix matrix(s_visual.vehicle->GetMatrix());
                CVector offset;

                // The driver's seat is mirrored on left-hand-drive cars, as
                // CPed::SetPedPositionInCar does it.
                if (base != VEHICLE_TYPE_BIKE && base != VEHICLE_TYPE_BOAT)
                    seat.x = -seat.x;
                offset = Multiply3x3(matrix, seat);
                pedPlace = matrix.GetTranslate() + offset;
                pedHeadingNow = s_visual.vehicle->GetHeading();
            }
        }

        // The driver is drawn, not hidden behind the car; collision stays off
        // so the ghost cannot block the local player.
        ped->m_nFlags.bIsVisible = true;
        ped->SetUsesCollision(!seated);
        // Remove/Add, as CPed::Teleport does: it moves the ped between the
        // world's sector lists, which a bare SetPosition would not.
        CWorld::Remove(ped);
        ped->SetPosition(pedPlace);
        ped->SetHeading(pedHeadingNow);
        CWorld::Add(ped);
        ped->m_fCurrentHeading = pedHeadingNow;
        ped->m_fDesiredHeading = pedHeadingNow;
        ped->SetMoveSpeed(0.0f, 0.0f, 0.0f);
        ped->SetTurnSpeed(0.0f, 0.0f, 0.0f);
        // CPed::SetHealth has no implementation in this decompilation yet; the
        // fields are public and the ped is undamageable, so write them directly.
        ped->m_nHealth = s_remote.health > 1.0f ? s_remote.health : 100.0f;
        ped->m_nArmour = s_remote.armour > 0.0f ? s_remote.armour : 0.0f;

        if (inVehicle) {
            // Nothing keeps a taskless pedestrian's state on its own.
            ped->SetMoveState(PEDMOVE_STILL);
            ped->m_eMoveStateAnim = PEDMOVE_STILL;

            if (seated) {
                AssocGroupId group;
                AnimationId animId;

                DriverAnimation(s_visual.vehicle, group, animId);
                // A bike's animation lives in its own block, streamed with the
                // bike. Until it is there, a car's sitting pose keeps the ghost
                // in the seat instead of standing through it.
                if (!AnimationGroupLoaded((int)group)) {
                    const char *blockName = CAnimManager::GetAnimBlockName(group);
                    int blockIndex = CAnimManager::GetAnimationBlockIndex(blockName);
                    if (blockIndex >= 0)
                        CStreaming::RequestAnimations(blockIndex, STRFLAG_FORCE_LOAD);
                    group = ANIM_STD_PED;
                    animId = ANIM_STD_CAR_SIT;
                }
                ForceAnimation(ped, group, animId, -1.0f, 1.0f);
            }
        } else if (s_remote.action == COOP_ACTION_MELEE) {
            PlayMeleeAnimation(ped, s_remote.actionGroup, s_remote.actionAnim, s_remote.actionTime);
        } else {
            // The four full-body animations that show how the ghost moves.
            eMoveState animState;
            AnimationId animId;
            float rate = 1.0f;

            if (s_visual.animSpeed > 5.5f) {
                animState = PEDMOVE_SPRINT;
                animId = ANIM_STD_RUNFAST;
            } else if (s_visual.animSpeed > 2.2f) {
                animState = PEDMOVE_RUN;
                animId = ANIM_STD_RUN;
            } else if (s_visual.animSpeed > 0.35f) {
                animState = PEDMOVE_WALK;
                animId = ANIM_STD_WALK;
            } else {
                animState = PEDMOVE_STILL;
                animId = ANIM_STD_IDLE;
            }
            s_visual.moveState = (uint8)animState;

            // Keep the stride roughly in step with the sliding.
            if (animState != PEDMOVE_STILL) {
                float nominal = animState == PEDMOVE_WALK ? 1.2f : (animState == PEDMOVE_RUN ? 4.5f : 7.0f);
                rate = s_visual.animSpeed / nominal;
                if (rate < 0.6f)
                    rate = 0.6f;
                if (rate > 1.6f)
                    rate = 1.6f;
            }

            // A pedestrian with no AI task does not keep its move state or its
            // animation: the game's own processing kept putting the ghost back
            // into its standing pose while it slid around. So the state is
            // written every frame and the locomotion animation's weight is set
            // directly, after the world's update, which is what this frame
            // draws.
            ped->SetMoveState(animState);
            ped->m_eMoveStateAnim = animState;
            ForceAnimation(ped, ped->m_motionAnimGroup, animId, -1.0f, rate);
        }

        ped->UpdateRwMatrix();
        ped->UpdateRwFrame();
    }
}

// ---- packets ----------------------------------------------------------------

// The fighting animations are ordinary clump associations; find the one the
// local player is playing. Any melee group is accepted (the unarmed styles
// and the melee weapons), so a punch, a kick and a bat swing all sync with the
// same code.
bool FindMeleeAnimation(CPed *ped, uint8 &group, uint16 &animId, float &time)
{
    CAnimBlendAssociation *anim;
    CAnimBlendAssociation *best = NULL;

    if (ped == NULL || ped->m_pRwObject == NULL)
        return false;

    anim = RpAnimBlendClumpGetFirstAssociation((RpClump *)ped->m_pRwObject);
    while (anim) {
        int grp = anim->GetAnimGrp();
        int id = anim->GetAnimId();
        // The fighting idle is a stance the player can hold while walking; it
        // must not replace the walking animation. Attacks, hits and blocks are
        // short actions and are worth sending.
        if (grp >= ANIM_MELEE_UNARMED_1 && grp <= ANIM_MELEE_KICK_STD &&
            id >= ANIM_MELEE_ATTACK_1 && id < ANIM_MELEE_IDLE &&
            !anim->IsFlagSet(ABA_FLAG_ISPARTIAL) && anim->GetBlendAmount() > 0.35f &&
            (best == NULL || anim->GetBlendAmount() > best->GetBlendAmount()))
            best = anim;
        anim = RpAnimBlendGetNextAssociation(anim);
    }

    if (best == NULL)
        return false;

    group = (uint8)best->GetAnimGrp();
    animId = (uint16)best->GetAnimId();
    time = best->GetCurrentTime();
    return true;
}

void SendState(uint32 now)
{
    CPlayerPed *ped;
    CVehicle *vehicle = NULL;
    CoopState packet;
    bool inVehicle;
    uint8 actionGroup = 0;
    uint16 actionAnim = 0;
    float actionTime = 0.0f;

    ped = CWorld::Players[0].pPed;
    if (ped == NULL)
        return;

    inVehicle = ped->m_nPedFlags.bInVehicle && ped->m_pMyVehicle != NULL;
    if (inVehicle)
        vehicle = ped->m_pMyVehicle;

    memset(&packet, 0, sizeof(packet));
    packet.type = COOP_MSG_STATE;
    packet.version = COOP_PROTOCOL;
    packet.playerId = s_playerId;
    packet.flags = inVehicle ? COOP_STATE_IN_VEHICLE : 0;
    packet.sequence = s_sequence++;
    packet.health = ped->m_nHealth;
    packet.armour = ped->m_nArmour;
    packet.moveState = (uint8)ped->m_eMoveState;
    packet.hour = CClock::GetGameClockHours();
    packet.minute = CClock::GetGameClockMinutes();
    packet.day = CClock::GetGameClockDays();
    packet.weather = (uint8)CWeather::NewWeatherType;
    if (FindMeleeAnimation(ped, actionGroup, actionAnim, actionTime)) {
        packet.action = COOP_ACTION_MELEE;
        packet.actionGroup = actionGroup;
        packet.actionAnim = actionAnim;
        packet.actionTime = actionTime;
    }

    if (vehicle) {
        CVector pos = vehicle->GetPosition();
        CVector speed = vehicle->m_vecMoveSpeed;
        packet.px = pos.x;
        packet.py = pos.y;
        packet.pz = pos.z;
        packet.vx = speed.x;
        packet.vy = speed.y;
        packet.vz = speed.z;
        packet.heading = vehicle->GetHeading();
        packet.vehicleModel = (uint16)vehicle->GetModelIndex();
        packet.vpx = pos.x;
        packet.vpy = pos.y;
        packet.vpz = pos.z;
        packet.vvx = speed.x;
        packet.vvy = speed.y;
        packet.vvz = speed.z;
        packet.vheading = vehicle->GetHeading();
    } else {
        CVector pos = ped->GetPosition();
        CVector speed = ped->m_vecMoveSpeed;
        packet.px = pos.x;
        packet.py = pos.y;
        packet.pz = pos.z;
        packet.vx = speed.x;
        packet.vy = speed.y;
        packet.vz = speed.z;
        packet.heading = ped->GetHeading();
    }

    SendTo(&packet, sizeof(packet));
    s_lastSend = now;
}

void SendChat(const char *text, uint32 now)
{
    CoopChat packet;

    memset(&packet, 0, sizeof(packet));
    packet.type = COOP_MSG_CHAT;
    packet.version = COOP_PROTOCOL;
    packet.playerId = s_playerId;
    CopyText(packet.name, s_config.name, sizeof(packet.name));
    CopyText(packet.text, text, sizeof(packet.text));

    SendTo(&packet, sizeof(packet));
    AddChatLine(packet.name, packet.text, now);
}

// A tiny round-trip probe. The answer comes back from the other phone, so the
// number includes the relay when the room goes through the broker: it is the
// delay a button press really sees, not a guess.
void SendPing(uint32 now)
{
    CoopPing packet;

    memset(&packet, 0, sizeof(packet));
    packet.type = COOP_MSG_PING;
    packet.version = COOP_PROTOCOL;
    packet.playerId = s_playerId;
    packet.nonce = ++s_pingNonce;

    s_pingSent = now;
    s_lastPing = now;
    SendTo(&packet, sizeof(packet));
}

void SendPong(uint32 nonce)
{
    CoopPing packet;

    memset(&packet, 0, sizeof(packet));
    packet.type = COOP_MSG_PONG;
    packet.version = COOP_PROTOCOL;
    packet.playerId = s_playerId;
    packet.nonce = nonce;
    SendTo(&packet, sizeof(packet));
}

void HandleHello(const sockaddr_in *from, const CoopHello &hello)
{
    uint32 now = NowMs();

    if (hello.version != COOP_PROTOCOL) {
        SendReject(from, COOP_REJECT_VERSION);
        return;
    }
    // On the LAN a second player is refused; in a room there is only one other
    // player and a reconnect sends HELLO again, so take it as the peer.
    if (!s_config.online && s_connected && (!from || !SameAddress(*from, s_peer))) {
        SendReject(from, COOP_REJECT_FULL);
        return;
    }

    if (from)
        s_peer = *from;
    s_hasPeer = true;
    s_connected = true;
    s_lastReceive = now;
    CopyText(s_peerName, hello.name, sizeof(s_peerName));

    CoopWelcome welcome;
    memset(&welcome, 0, sizeof(welcome));
    welcome.type = COOP_MSG_WELCOME;
    welcome.version = COOP_PROTOCOL;
    welcome.playerId = s_playerId;
    welcome.reason = 0;
    CopyText(welcome.name, s_config.name, sizeof(welcome.name));
    SendTo(&welcome, sizeof(welcome));
}

void HandleWelcome(const CoopWelcome &welcome)
{
    if (welcome.version != COOP_PROTOCOL) {
        SetStatus("CO-OP: the host runs another build");
        return;
    }
    if (welcome.reason != 0) {
        SetStatus(welcome.reason == COOP_REJECT_FULL ? "CO-OP: the host already has a player"
                                                     : "CO-OP: the host refused the connection");
        return;
    }

    s_connected = true;
    s_lastReceive = NowMs();
    CopyText(s_peerName, welcome.name, sizeof(s_peerName));
}

// Both games keep their own clock and weather; matching them when the player
// joins makes the two worlds look like one session.
void SyncWorldFromHost()
{
    if (s_remote.hour < 24 && s_remote.minute < 60)
        CClock::SetGameClock(s_remote.hour, s_remote.minute, s_remote.day > 0 ? s_remote.day : 1);
    if (s_remote.weather < WEATHER_LAST) {
        CWeather::OldWeatherType = s_remote.weather;
        CWeather::NewWeatherType = s_remote.weather;
    }
}

// A joining player who loaded a save on the other side of the map would never
// meet the host. Move them once, next to the host's first known position. Only
// in freeroam and on foot, so a mission or an interior is never disturbed.
// Returns true when there is nothing left to wait for.
bool JoinHostArea(uint32 now)
{
    CPlayerPed *ped = CWorld::Players[0].pPed;
    float dx, dy, dist;
    CVector target;

    if (s_config.mode != COOP_JOIN || !s_remote.valid)
        return true;

    // The player may still be loading a save; try again next frame.
    if (ped == NULL)
        return false;
    if (ped->m_nPedFlags.bInVehicle)
        return true;
    if (CTheScripts::IsPlayerOnAMission())
        return true;
    if (s_remote.pz < -60.0f || s_remote.pz > 300.0f) // an interior or flying
        return true;

    dx = ped->GetPosition().x - s_remote.px;
    dy = ped->GetPosition().y - s_remote.py;
    dist = sqrtf(dx * dx + dy * dy);
    if (dist < COOP_JOIN_DISTANCE)
        return true;

    target = CVector(s_remote.px + 1.6f, s_remote.py + 1.6f, s_remote.pz + 0.2f);
    // Load the collision under the destination first; a long jump would
    // otherwise drop the player through ground that has not streamed yet.
    CStreaming::LoadSceneCollision(target);
    ped->Teleport(target, true);
    ped->SetHeading(s_remote.heading);
    AddChatLine("CO-OP", "you joined the host's area", now);
    return true;
}

void HandleState(const CoopState &packet, uint32 now)
{
    bool vehicleChanged;
    bool first;
    float dt;

    // A packet that overtook a newer one (possible on the relay) must not move
    // the ghost back: keep the newest pose.
    if (s_remote.valid && (int32)(packet.sequence - s_remote.sequence) <= 0)
        return;

    first = !s_remote.valid;

    vehicleChanged = s_remote.valid &&
                     (((packet.flags ^ s_remote.flags) & COOP_STATE_IN_VEHICLE) != 0 ||
                      packet.vehicleModel != s_remote.vehicleModel);

    if (s_remote.valid && s_remote.time != 0 && !vehicleChanged) {
        dt = (now - s_remote.time) / 1000.0f;
        if (dt > 0.005f && dt < 0.5f) {
            float vx = (packet.px - s_remote.px) / dt;
            float vy = (packet.py - s_remote.py) / dt;
            float vvx = (packet.vpx - s_remote.vpx) / dt;
            float vvy = (packet.vpy - s_remote.vpy) / dt;
            float headingRate = NormaliseAngle(packet.heading - s_remote.heading) / dt;
            float vheadingRate = NormaliseAngle(packet.vheading - s_remote.vheading) / dt;
            float magnitude;

            // A respawn or a warp is not movement: do not predict through it.
            magnitude = sqrtf(vx * vx + vy * vy);
            if (magnitude > COOP_MAX_SPEED) {
                vx = vx / magnitude * COOP_MAX_SPEED;
                vy = vy / magnitude * COOP_MAX_SPEED;
            }
            magnitude = sqrtf(vvx * vvx + vvy * vvy);
            if (magnitude > COOP_MAX_SPEED) {
                vvx = vvx / magnitude * COOP_MAX_SPEED;
                vvy = vvy / magnitude * COOP_MAX_SPEED;
            }
            if (headingRate > COOP_MAX_TURN)
                headingRate = COOP_MAX_TURN;
            if (headingRate < -COOP_MAX_TURN)
                headingRate = -COOP_MAX_TURN;
            if (vheadingRate > COOP_MAX_TURN)
                vheadingRate = COOP_MAX_TURN;
            if (vheadingRate < -COOP_MAX_TURN)
                vheadingRate = -COOP_MAX_TURN;

            // Half new, half old: a 30 Hz measurement is noisy enough that
            // using it raw makes the ghost shiver between packets.
            s_remote.velx += (vx - s_remote.velx) * 0.5f;
            s_remote.vely += (vy - s_remote.vely) * 0.5f;
            s_remote.vvelx += (vvx - s_remote.vvelx) * 0.5f;
            s_remote.vvely += (vvy - s_remote.vvely) * 0.5f;
            s_remote.headingRate += (headingRate - s_remote.headingRate) * 0.5f;
            s_remote.vheadingRate += (vheadingRate - s_remote.vheadingRate) * 0.5f;
        }
    } else {
        s_remote.velx = 0.0f;
        s_remote.vely = 0.0f;
        s_remote.vvelx = 0.0f;
        s_remote.vvely = 0.0f;
        s_remote.headingRate = 0.0f;
        s_remote.vheadingRate = 0.0f;
    }

    s_remote.valid = true;
    s_remote.flags = packet.flags;
    s_remote.sequence = packet.sequence;
    s_remote.time = now;
    s_remote.health = packet.health;
    s_remote.armour = packet.armour;
    s_remote.px = packet.px;
    s_remote.py = packet.py;
    s_remote.pz = packet.pz;
    s_remote.vx = packet.vx;
    s_remote.vy = packet.vy;
    s_remote.vz = packet.vz;
    s_remote.heading = packet.heading;
    s_remote.moveState = packet.moveState;
    s_remote.vehicleModel = packet.vehicleModel;
    s_remote.vpx = packet.vpx;
    s_remote.vpy = packet.vpy;
    s_remote.vpz = packet.vpz;
    s_remote.vvx = packet.vvx;
    s_remote.vvy = packet.vvy;
    s_remote.vvz = packet.vvz;
    s_remote.vheading = packet.vheading;
    s_remote.hour = packet.hour;
    s_remote.minute = packet.minute;
    s_remote.day = packet.day;
    s_remote.weather = packet.weather;
    s_remote.action = packet.action;
    s_remote.actionGroup = packet.actionGroup;
    s_remote.actionAnim = packet.actionAnim;
    s_remote.actionTime = packet.actionTime;
    s_lastReceive = now;

    // The first state packet is also the moment the joining phone can put its
    // player into the host's part of the map. The player may still be on the
    // loading screen, so the move is retried by PortCoopTick.
    if (first && s_config.mode == COOP_JOIN) {
        SyncWorldFromHost();
        s_joinPending = true;
        s_joinDeadline = now + 30000;
    }
}

void Disconnect(const char *reason)
{
    s_connected = false;
    s_remote.valid = false;
    s_rtt = 0;
    s_pingSent = 0;
    s_lastPing = 0;
    DespawnVisual();
    if (s_config.mode == COOP_HOST) {
        s_hasPeer = false;
        memset(&s_peer, 0, sizeof(s_peer));
    }
    SetStatus(reason);
}

void DispatchPacket(CoopPacket &packet, ssize_t length, const sockaddr_in *from, uint32 now)
{
    bool fromPeer = from != NULL && SameAddress(*from, s_peer);
    // In a room both phones subscribe to the same topic, so each also gets
    // back what it published. The packets carry the sender's role (0 host,
    // 1 join); a phone ignores its own role and takes the other one.
    bool otherPlayer = s_config.online && from == NULL;

    switch (packet.type) {
    case COOP_MSG_HELLO:
        if (s_config.mode == COOP_HOST && length >= (ssize_t)sizeof(CoopHello) &&
            (!s_config.online || packet.hello.playerId != s_playerId))
            HandleHello(s_config.online ? NULL : from, packet.hello);
        break;

    case COOP_MSG_WELCOME:
        if (s_config.mode == COOP_JOIN && length >= (ssize_t)sizeof(CoopWelcome) &&
            ((otherPlayer && packet.welcome.playerId != s_playerId) || fromPeer))
            HandleWelcome(packet.welcome);
        break;

    case COOP_MSG_REJECT:
        if (s_config.mode == COOP_JOIN && !s_config.online && fromPeer &&
            length >= (ssize_t)sizeof(CoopReject))
            SetStatus(packet.reject.reason == COOP_REJECT_FULL ? "CO-OP: the host already has a player"
                                                               : "CO-OP: the host runs another build");
        break;

    case COOP_MSG_STATE:
        if (s_connected && length >= (ssize_t)sizeof(CoopState) &&
            (fromPeer || (otherPlayer && packet.state.playerId != s_playerId)))
            HandleState(packet.state, now);
        break;

    case COOP_MSG_CHAT: {
        if (!s_connected || length < (ssize_t)sizeof(CoopChat) ||
            !(fromPeer || (otherPlayer && packet.chat.playerId != s_playerId)))
            break;
        packet.chat.name[sizeof(packet.chat.name) - 1] = 0;
        packet.chat.text[sizeof(packet.chat.text) - 1] = 0;
        AddChatLine(packet.chat.name, packet.chat.text, now);
        s_lastReceive = now;
        break;
    }

    case COOP_MSG_BYE:
        if (s_connected && (fromPeer || (otherPlayer && packet.bye.playerId != s_playerId))) {
            if (s_config.mode == COOP_HOST)
                Disconnect("CO-OP: the other player left");
            else
                Disconnect("CO-OP: the host closed the game");
        }
        break;

    case COOP_MSG_PING:
        if (s_connected && length >= (ssize_t)sizeof(CoopPing) &&
            (fromPeer || (otherPlayer && packet.ping.playerId != s_playerId)))
            SendPong(packet.ping.nonce);
        break;

    case COOP_MSG_PONG:
        if (s_connected && length >= (ssize_t)sizeof(CoopPing) && packet.ping.version == COOP_PROTOCOL &&
            (fromPeer || (otherPlayer && packet.ping.playerId != s_playerId)) &&
            packet.ping.nonce == s_pingNonce && s_pingSent != 0) {
            uint32 rtt = now - s_pingSent;
            if (rtt > 60000)
                rtt = 60000; // a stale probe is worse than none
            s_rtt = s_rtt == 0 ? rtt : (s_rtt * 3 + rtt) / 4;
            s_pingSent = 0;
        }
        break;

    default:
        break;
    }
}

void ReceivePackets(uint32 now)
{
    int i;

    for (i = 0; i < 32; i++) {
        CoopPacket packet;
        sockaddr_in from;
        socklen_t fromLength = sizeof(from);
        ssize_t length;

        memset(&packet, 0, sizeof(packet));
        length = recvfrom(s_socket, &packet, sizeof(packet), 0, (sockaddr *)&from, &fromLength);
        if (length <= 0)
            break;
        if (length < 2)
            continue;

        DispatchPacket(packet, length, &from, now);
    }
}

void UpdateStatusLine(uint32 now)
{
    char line[192];

    if (s_configFailed) {
        (void)now;
        return;
    }

    if (s_config.online) {
        if (!MqttReady()) {
            snprintf(line, sizeof(line), "CO-OP ONLINE %s | %s", s_config.room, s_mqttStatus);
        } else if (s_config.mode == COOP_HOST) {
            if (s_connected)
                snprintf(line, sizeof(line), "CO-OP ONLINE %s | %s joined", s_config.room,
                         s_peerName[0] ? s_peerName : "player");
            else
                snprintf(line, sizeof(line), "CO-OP ONLINE %s | waiting for a player", s_config.room);
        } else {
            if (s_connected)
                snprintf(line, sizeof(line), "CO-OP ONLINE %s | %s", s_config.room,
                         s_peerName[0] ? s_peerName : "host");
            else
                snprintf(line, sizeof(line), "CO-OP ONLINE %s | connecting", s_config.room);
        }
        SetStatus(line);
        return;
    }

    switch (s_config.mode) {
    case COOP_OFF:
        SetStatus("");
        return;

    case COOP_HOST:
        if (s_connected)
            snprintf(line, sizeof(line), "CO-OP HOST %s:%d | %s joined", s_localAddress, s_config.port,
                     s_peerName[0] ? s_peerName : "player");
        else
            snprintf(line, sizeof(line), "CO-OP HOST %s:%d | waiting for a player", s_localAddress,
                     s_config.port);
        // A tailnet/VPN address reaches this phone from any network; it is a
        // second address, so show it under the Wi-Fi one.
        if (s_altAddress[0]) {
            size_t used = strlen(line);
            snprintf(line + used, sizeof(line) - used, "\nCO-OP INTERNET %s:%d", s_altAddress, s_config.port);
        }
        SetStatus(line);
        break;

    case COOP_JOIN:
        if (s_connected)
            snprintf(line, sizeof(line), "CO-OP JOIN %s:%d | %s", s_config.address, s_config.port,
                     s_peerName[0] ? s_peerName : "host");
        else
            snprintf(line, sizeof(line), "CO-OP JOIN %s:%d | connecting", s_config.address, s_config.port);
        SetStatus(line);
        break;
    }

    (void)now;
}

} // namespace

// ---- the interface main.c and CGame::Process call ---------------------------

extern "C" void PortCoopInitialise(void)
{
    const char *mode;
    const char *value;

    memset(&s_config, 0, sizeof(s_config));
    s_config.mode = COOP_OFF;
    CopyText(s_config.name, "Player", sizeof(s_config.name));
    s_config.port = COOP_DEFAULT_PORT;
    s_localAddress[0] = 0;
    s_altAddress[0] = 0;
    s_configFailed = false;

    mode = getenv("GTASA_PORT_COOP");
    if (mode && !strcmp(mode, "host"))
        s_config.mode = COOP_HOST;
    else if (mode && !strcmp(mode, "join"))
        s_config.mode = COOP_JOIN;

    if (s_config.mode == COOP_OFF) {
        SetStatus("");
        BuildHud(NowMs());
        return;
    }

    value = getenv("GTASA_PORT_COOP_NAME");
    if (value && *value)
        CopyText(s_config.name, value, sizeof(s_config.name));

    value = getenv("GTASA_PORT_COOP_ADDR");
    if (value)
        CopyText(s_config.address, value, sizeof(s_config.address));

    value = getenv("GTASA_PORT_COOP_PORT");
    if (value && *value) {
        int port = atoi(value);
        if (ValidPort(port))
            s_config.port = port;
    }

    value = getenv("GTASA_PORT_COOP_ONLINE");
    s_config.online = value && (!strcmp(value, "1") || !strcmp(value, "on") || !strcmp(value, "true"));
    srand((unsigned)time(NULL) ^ (unsigned)getpid());

    if (s_config.online) {
        value = getenv("GTASA_PORT_COOP_ROOM");
        if (value)
            CopyText(s_config.room, value, sizeof(s_config.room));
        SanitiseRoom(s_config.room);
        if (!s_config.room[0] && s_config.mode == COOP_HOST)
            GenerateRoom(s_config.room, sizeof(s_config.room));
    }

    s_playerId = s_config.mode == COOP_HOST ? 0 : 1;
    s_hasPeer = false;
    s_connected = false;
    s_lastReceive = 0;
    s_lastSend = 0;
    s_lastHello = 0;
    s_lastTick = NowMs();
    s_lastPing = 0;
    s_pingNonce = 0;
    s_pingSent = 0;
    s_rtt = 0;
    s_joinPending = false;
    s_joinDeadline = 0;

    FindLocalAddress(s_localAddress, sizeof(s_localAddress), s_altAddress, sizeof(s_altAddress));

    if (s_config.online) {
        if (s_config.mode == COOP_JOIN && s_config.room[0] == 0) {
            s_configFailed = true;
            SetStatus("CO-OP ONLINE: enter the room code in the launcher");
            BuildHud(NowMs());
            return;
        }
        if (!OpenOnline()) {
            s_configFailed = true;
            BuildHud(NowMs());
            return;
        }
    } else {
        if (s_config.mode == COOP_JOIN && s_config.address[0] == 0) {
            s_configFailed = true;
            SetStatus("CO-OP: enter the host's address in the launcher");
            BuildHud(NowMs());
            return;
        }

        if (!OpenSocket()) {
            s_configFailed = true;
            BuildHud(NowMs());
            return;
        }
    }

    UpdateStatusLine(NowMs());
    BuildHud(NowMs());
    if (s_config.online)
        fprintf(stderr, "coop: %s online, room %s, name %s\n", s_config.mode == COOP_HOST ? "host" : "join",
                s_config.room, s_config.name);
    else
        fprintf(stderr, "coop: %s on port %d, name %s%s%s\n", s_config.mode == COOP_HOST ? "host" : "join",
                s_config.port, s_config.name, s_config.mode == COOP_JOIN ? ", host " : "",
                s_config.mode == COOP_JOIN ? s_config.address : "");
}

extern "C" void PortCoopTick(void)
{
    uint32 now;
    char queued[COOP_PORT_RETRIES][COOP_CHAT_LENGTH];
    int queuedCount;
    int i;

    if (s_config.mode == COOP_OFF || s_configFailed)
        return;

    now = NowMs();

    // Chat typed in the overlay since the last frame. The UI thread owns the
    // queue, so take it out under the lock, then send on this thread.
    pthread_mutex_lock(&s_lock);
    queuedCount = s_chatInCount;
    for (i = 0; i < queuedCount; i++)
        CopyText(queued[i], s_chatIn[i], COOP_CHAT_LENGTH);
    s_chatInCount = 0;
    pthread_mutex_unlock(&s_lock);

    for (i = 0; i < queuedCount; i++)
        if (s_connected)
            SendChat(queued[i], now);

    if (s_config.online)
        MqttTick(now);
    else if (s_socket >= 0)
        ReceivePackets(now);

    if (s_config.online || s_socket >= 0) {
        if (s_config.mode == COOP_JOIN && !s_connected && now - s_lastHello >= COOP_HELLO_INTERVAL) {
            CoopHello hello;
            memset(&hello, 0, sizeof(hello));
            hello.type = COOP_MSG_HELLO;
            hello.version = COOP_PROTOCOL;
            hello.playerId = s_playerId;
            CopyText(hello.name, s_config.name, sizeof(hello.name));
            SendTo(&hello, sizeof(hello));
            s_lastHello = now;
        }

        if (s_connected && s_lastReceive != 0 && now - s_lastReceive > COOP_TIMEOUT) {
            Disconnect(s_config.mode == COOP_HOST ? "CO-OP: the other player disconnected"
                                                  : "CO-OP: lost the host, retrying");
        }

        if (s_connected && now - s_lastSend >= COOP_STATE_INTERVAL)
            SendState(now);

        if (s_connected && now - s_lastPing >= COOP_PING_INTERVAL)
            SendPing(now);
    }

    ApplyVisual(now);
    if (s_joinPending) {
        if (JoinHostArea(now) || now > s_joinDeadline)
            s_joinPending = false;
    }
    UpdateStatusLine(now);
    BuildHud(now);
    s_lastTick = now;
}

extern "C" void PortCoopChat(const char *text)
{
    char clean[COOP_CHAT_LENGTH];
    int i;

    if (s_config.mode == COOP_OFF || !text)
        return;

    memset(clean, 0, sizeof(clean));
    CopyText(clean, text, sizeof(clean));
    for (i = 0; clean[i]; i++)
        if ((unsigned char)clean[i] < 0x20)
            clean[i] = ' ';

    if (!clean[0])
        return;

    pthread_mutex_lock(&s_lock);
    if (s_chatInCount < COOP_PORT_RETRIES) {
        CopyText(s_chatIn[s_chatInCount], clean, COOP_CHAT_LENGTH);
        s_chatInCount++;
    }
    pthread_mutex_unlock(&s_lock);
}

extern "C" void PortCoopHud(char *out, int size)
{
    if (!out || size <= 0)
        return;

    pthread_mutex_lock(&s_lock);
    CopyText(out, s_hud, size);
    pthread_mutex_unlock(&s_lock);
}

extern "C" int PortCoopEnabled(void)
{
    return s_config.mode != COOP_OFF;
}
