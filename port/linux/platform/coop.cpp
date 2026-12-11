// Private LAN co-op for the port: two phones, the same game, freeroam.
//
// Each game keeps running its own world. A player sends its own player ped (and
// the vehicle it drives) to the other phone about 20 times a second, and the
// other phone shows it as a ghost: a second, ordinary pedestrian with the same
// CJ model, moved by the received transform, plus a copy of the car when the
// player is driving. Nothing else is synced in this first version: traffic,
// pedestrians, police, weather, missions and damage stay local to each phone.
//
// Why an ordinary CPed and not CWorld::Players[1].pPed: the game treats a second
// player slot as split-screen co-op (CGameLogic::IsCoopGameGoingOn, the 2-player
// mission opcodes, the death check on player 2). Using a mission-created
// pedestrian leaves all of that alone. The ghost is hidden while its player is
// in a car and only the car copy is shown; that avoids faking the seated
// animation, which needs the game's own car-entry task.
//
// This file is part of the port's platform layer, so it is compiled into the
// desktop builds too; without coop= in launcher.conf (or the environment) it
// does nothing at all.
#include "coop.h"

#include "Control/carctrl.h"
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
#include "Vehicles/Vehicle.h"

#include <arpa/inet.h>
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
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

namespace
{

// ---- tuning -----------------------------------------------------------------

const uint8 COOP_PROTOCOL = 1;

const int COOP_DEFAULT_PORT = 7777;
const int COOP_NAME_LENGTH = 24;
const int COOP_CHAT_LENGTH = 96;
const int COOP_PORT_RETRIES = 4; // HELLO lines queued by the UI wait for the game thread

const uint32 COOP_STATE_INTERVAL = 50;   // 20 Hz, milliseconds
const uint32 COOP_HELLO_INTERVAL = 1500; // until the host answers
const uint32 COOP_TIMEOUT = 6000;        // no packet at all: the peer is gone
const uint32 COOP_CHAT_LIFETIME = 12000; // a chat line stays in the overlay this long
const int COOP_CHAT_LINES = 4;           // ...and only the newest few fit
const int COOP_HUD_SIZE = 1400;

const float COOP_SNAP_DISTANCE = 45.0f; // a bigger jump is a respawn, not movement
const float COOP_INTERPOLATION = 12.0f; // per second, roughly a 80 ms lag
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
    char name[COOP_NAME_LENGTH];
    char address[64];
    int port;
};

struct RemoteState
{
    bool valid;
    uint8 flags;
    uint32 sequence;
    float health;
    float armour;
    float px, py, pz;
    float vx, vy, vz;
    float heading;
    uint8 moveState;
    uint16 vehicleModel;
    float vpx, vpy, vpz;
    float vvx, vvy, vvz;
    float vheading;
};

struct Visual
{
    CPed *ped;
    CVehicle *vehicle;
    uint16 vehicleModel;
    bool vehicleWaiting;
    bool initialised;
    uint8 moveState;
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

bool OpenSocket()
{
    sockaddr_in local;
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
    if (s_socket < 0 || !s_hasPeer)
        return;
    sendto(s_socket, data, (size_t)length, 0, (sockaddr *)&s_peer, sizeof(s_peer));
}

void SendReject(const sockaddr_in &to, uint8 reason)
{
    CoopReject packet;
    memset(&packet, 0, sizeof(packet));
    packet.type = COOP_MSG_REJECT;
    packet.version = COOP_PROTOCOL;
    packet.reason = reason;
    sendto(s_socket, &packet, sizeof(packet), 0, (const sockaddr *)&to, sizeof(to));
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
    // remote copy and would be dragged around by the network afterwards.
    vehicle->m_nVehicleFlags.bIsLocked = true;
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

void ApplyVisual(uint32 now)
{
    bool inVehicle;
    CVector pedTarget;
    CVector vehicleTarget;
    float dt;
    float factor;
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
    pedTarget = CVector(s_remote.px, s_remote.py, s_remote.pz);
    vehicleTarget = CVector(s_remote.vpx, s_remote.vpy, s_remote.vpz);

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

    if (snap) {
        s_visual.pedPos = pedTarget;
        s_visual.pedHeading = s_remote.heading;
        s_visual.vehiclePos = vehicleTarget;
        s_visual.vehicleHeading = s_remote.vheading;
        s_visual.initialised = true;
        s_visual.moveState = 255;
    } else {
        MoveTowards(s_visual.pedPos, pedTarget, factor);
        MoveTowards(s_visual.vehiclePos, vehicleTarget, factor);
        s_visual.pedHeading += NormaliseAngle(s_remote.heading - s_visual.pedHeading) * factor;
        s_visual.vehicleHeading += NormaliseAngle(s_remote.vheading - s_visual.vehicleHeading) * factor;
    }

    // The pedestrian. It keeps following the network even while hidden, so its
    // first frame after leaving a car is already in the right place.
    if (s_visual.ped) {
        CPed *ped = s_visual.ped;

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

        ped->m_nFlags.bIsVisible = !inVehicle || s_visual.vehicle == NULL;
        // While hidden inside its car copy the ghost must not block the local
        // player with an invisible body.
        ped->SetUsesCollision(ped->m_nFlags.bIsVisible);
        // Remove/Add, as CPed::Teleport does: it moves the ped between the
        // world's sector lists, which a bare SetPosition would not.
        CWorld::Remove(ped);
        ped->SetPosition(s_visual.pedPos);
        ped->SetHeading(s_visual.pedHeading);
        CWorld::Add(ped);
        ped->m_fCurrentHeading = s_visual.pedHeading;
        ped->m_fDesiredHeading = s_visual.pedHeading;
        ped->SetMoveSpeed(0.0f, 0.0f, 0.0f);
        ped->SetTurnSpeed(0.0f, 0.0f, 0.0f);
        // CPed::SetHealth has no implementation in this decompilation yet; the
        // fields are public and the ped is undamageable, so write them directly.
        ped->m_nHealth = s_remote.health > 1.0f ? s_remote.health : 100.0f;
        ped->m_nArmour = s_remote.armour > 0.0f ? s_remote.armour : 0.0f;

        if (!inVehicle && s_visual.moveState != s_remote.moveState) {
            s_visual.moveState = s_remote.moveState;
            if (s_remote.moveState <= PEDMOVE_SPRINT) {
                ped->SetMoveState((eMoveState)s_remote.moveState);
                ped->SetMoveAnim();
            }
        }

        ped->UpdateRwMatrix();
        ped->UpdateRwFrame();
    }

    // The car copy. Its model streams like any other car; until it arrives the
    // pedestrian stays visible where it was last on foot.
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
}

// ---- packets ----------------------------------------------------------------

void SendState(uint32 now)
{
    CPlayerPed *ped;
    CVehicle *vehicle = NULL;
    CoopState packet;
    bool inVehicle;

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

void HandleHello(const sockaddr_in &from, const CoopHello &hello)
{
    uint32 now = NowMs();

    if (hello.version != COOP_PROTOCOL) {
        SendReject(from, COOP_REJECT_VERSION);
        return;
    }
    if (s_connected && !SameAddress(from, s_peer)) {
        SendReject(from, COOP_REJECT_FULL);
        return;
    }

    s_peer = from;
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

void HandleState(const CoopState &packet, uint32 now)
{
    s_remote.valid = true;
    s_remote.flags = packet.flags;
    s_remote.sequence = packet.sequence;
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
    s_lastReceive = now;
}

void Disconnect(const char *reason)
{
    s_connected = false;
    s_remote.valid = false;
    DespawnVisual();
    if (s_config.mode == COOP_HOST) {
        s_hasPeer = false;
        memset(&s_peer, 0, sizeof(s_peer));
    }
    SetStatus(reason);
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

        switch (packet.type) {
        case COOP_MSG_HELLO:
            if (s_config.mode == COOP_HOST && length >= (ssize_t)sizeof(CoopHello))
                HandleHello(from, packet.hello);
            break;

        case COOP_MSG_WELCOME:
            if (s_config.mode == COOP_JOIN && SameAddress(from, s_peer) && length >= (ssize_t)sizeof(CoopWelcome))
                HandleWelcome(packet.welcome);
            break;

        case COOP_MSG_REJECT:
            if (s_config.mode == COOP_JOIN && SameAddress(from, s_peer) && length >= (ssize_t)sizeof(CoopReject))
                SetStatus(packet.reject.reason == COOP_REJECT_FULL ? "CO-OP: the host already has a player"
                                                                   : "CO-OP: the host runs another build");
            break;

        case COOP_MSG_STATE:
            if (s_connected && SameAddress(from, s_peer) && length >= (ssize_t)sizeof(CoopState))
                HandleState(packet.state, now);
            break;

        case COOP_MSG_CHAT: {
            if (!s_connected || !SameAddress(from, s_peer) || length < (ssize_t)sizeof(CoopChat))
                break;
            packet.chat.name[sizeof(packet.chat.name) - 1] = 0;
            packet.chat.text[sizeof(packet.chat.text) - 1] = 0;
            AddChatLine(packet.chat.name, packet.chat.text, now);
            s_lastReceive = now;
            break;
        }

        case COOP_MSG_BYE:
            if (s_connected && SameAddress(from, s_peer)) {
                if (s_config.mode == COOP_HOST)
                    Disconnect("CO-OP: the other player left");
                else
                    Disconnect("CO-OP: the host closed the game");
            }
            break;

        default:
            break;
        }
    }
}

void UpdateStatusLine(uint32 now)
{
    char line[192];

    if (s_configFailed) {
        (void)now;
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

    s_playerId = s_config.mode == COOP_HOST ? 0 : 1;
    s_hasPeer = false;
    s_connected = false;
    s_lastReceive = 0;
    s_lastSend = 0;
    s_lastHello = 0;
    s_lastTick = NowMs();

    FindLocalAddress(s_localAddress, sizeof(s_localAddress), s_altAddress, sizeof(s_altAddress));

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

    UpdateStatusLine(NowMs());
    BuildHud(NowMs());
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

    if (s_socket >= 0) {
        ReceivePackets(now);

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
    }

    ApplyVisual(now);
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
