// SPDX-License-Identifier: MITNC-1.0-only
#pragma semicolon 1
#pragma newdecls required
#include <sourcemod>
#undef REQUIRE_EXTENSIONS
#include <sdktools>
#define REQUIRE_EXTENSIONS

#define AGPB_ZR_CONVAR "agpb_zr_available"
#define AGPB_ZR_ROSTER_CONVAR "agpb_zr_roles"
#define ZR_LIBRARY "zombiereloaded"
#define ZR_HUMAN_NATIVE "ZR_IsClientHuman"
#define ZR_ZOMBIE_NATIVE "ZR_IsClientZombie"

native bool ZR_IsClientHuman(int client);
native bool ZR_IsClientZombie(int client);

bool g_MapRunning;
bool g_RoundEnded;
bool g_RefreshQueued;
bool g_ZRLibraryRemoved;
int g_RefreshSerial;
int g_RosterHeartbeat;

public Plugin myinfo = {
    name = "AgPB Zombie:Reloaded Bridge",
    author = "AgPB",
    description = "Reports Zombie:Reloaded availability and live player roles to AgPB",
    version = "1.5.0",
    url = ""
};

public APLRes AskPluginLoad2(Handle myself, bool late, char[] error, int errMax)
{
    MarkNativeAsOptional(ZR_HUMAN_NATIVE);
    MarkNativeAsOptional(ZR_ZOMBIE_NATIVE);
    return APLRes_Success;
}

// No inputs or filter changes. Report only an output the map actually fired.
public void OnButtonPressed(const char[] output, int caller, int activator, float delay)
{
    if (!g_MapRunning || g_RoundEnded || caller <= MaxClients || caller >= GetMaxEntities())
        return;
    ConVar sink = FindConVar("agpb_ze_pressed");
    if (sink != null) {
        char event[40];
        FormatEx(event, sizeof(event), "%d %d", caller, GetGameTickCount());
        sink.SetString(event);
    }
}

public void OnPluginStart()
{
    if (GetFeatureStatus(FeatureType_Native, "HookEntityOutput") == FeatureStatus_Available)
        HookEntityOutput("func_button", "OnPressed", OnButtonPressed);
    HookEvent("player_spawn", OnPlayerLifecycle);
    HookEvent("player_death", OnPlayerLifecycle);
    HookEvent("player_team", OnPlayerLifecycle);
    HookEvent("round_start", OnRoundLifecycle, EventHookMode_PostNoCopy);
    HookEvent("round_end", OnRoundLifecycle, EventHookMode_PostNoCopy);
    // Some ZR builds provide the role natives without registering a plugin library.
    CreateTimer(0.5, PollBridge, _, TIMER_REPEAT);
}

public void OnAllPluginsLoaded()
{
    RefreshBridge();
}

public void OnConfigsExecuted()
{
    RefreshBridge();
}

public void OnMapStart()
{
    g_MapRunning = true;
    g_RoundEnded = false;
    g_RefreshQueued = false;
    StopReporting();
    QueueRosterRefresh();
}

public void OnMapEnd()
{
    g_MapRunning = false;
    g_RefreshQueued = false;
    StopReporting();
}

public void OnPluginPauseChange(bool pause)
{
    g_RefreshQueued = false;
    if (pause) {
        StopReporting();
    } else {
        // Map and round forwards may have been skipped while paused.
        char map[PLATFORM_MAX_PATH];
        g_MapRunning = GetCurrentMap(map, sizeof(map)) > 0;
        g_RoundEnded = false;
        QueueRosterRefresh();
    }
}

public void OnPluginEnd()
{
    StopReporting();
}

public void OnLibraryAdded(const char[] name)
{
    if (StrEqual(name, ZR_LIBRARY)) {
        g_ZRLibraryRemoved = false;
        QueueRosterRefresh();
    }
}

public void OnLibraryRemoved(const char[] name)
{
    if (StrEqual(name, ZR_LIBRARY)) {
        g_ZRLibraryRemoved = true;
        StopReporting();
    }
}

public void OnClientDisconnect(int client)
{
    InvalidateClient(client);
}

public void OnClientPutInServer(int client)
{
    InvalidateClient(client);
}

public void OnPlayerLifecycle(Event event, const char[] name, bool dontBroadcast)
{
    InvalidateUserId(event.GetInt("userid"));
}

public void OnRoundLifecycle(Event event, const char[] name, bool dontBroadcast)
{
    g_RoundEnded = StrEqual(name, "round_end");
    ClearRoster();
    QueueRosterRefresh();
}

public void ZR_OnClientInfected(int client, int attacker, bool motherInfect, bool respawnOverride, bool respawn)
{
    InvalidateClient(client);
}

public void ZR_OnClientHumanPost(int client, bool respawn, bool protect)
{
    InvalidateClient(client);
}

public Action PollBridge(Handle timer)
{
    RefreshBridge();
    return Plugin_Continue;
}

void InvalidateClient(int client)
{
    if (client > 0 && client <= MaxClients && IsClientConnected(client)) {
        InvalidateUserId(GetClientUserId(client));
    }
}

void InvalidateUserId(int userId)
{
    if (!g_MapRunning || g_RoundEnded || userId <= 0) {
        return;
    }

    ConVar signal = FindConVar(AGPB_ZR_ROSTER_CONVAR);
    if (signal != null) {
        char packet[16];
        FormatEx(packet, sizeof(packet), "drop %d", userId);
        signal.SetString(packet);
    }
    QueueRosterRefresh();
}

void QueueRosterRefresh()
{
    if (!g_MapRunning || g_RoundEnded || g_RefreshQueued) {
        return;
    }

    g_RefreshQueued = true;
    // Events can run before ZR's own spawn/team handlers.
    RequestFrame(RefreshQueuedRoster, ++g_RefreshSerial);
}

public void RefreshQueuedRoster(int serial)
{
    if (!g_RefreshQueued || serial != g_RefreshSerial) {
        return;
    }
    g_RefreshQueued = false;
    RefreshBridge();
}

void RefreshBridge()
{
    if (!g_MapRunning || g_RefreshQueued) {
        return;
    }
    if (!CanTestFeatures() || (!LibraryExists(ZR_LIBRARY)
        && GetFeatureStatus(FeatureType_Native, ZR_ZOMBIE_NATIVE) != FeatureStatus_Available
        && GetFeatureStatus(FeatureType_Native, ZR_HUMAN_NATIVE) != FeatureStatus_Available)) {
        g_ZRLibraryRemoved = false;
        StopReporting();
        return;
    }
    if (g_ZRLibraryRemoved && !LibraryExists(ZR_LIBRARY)) {
        return;
    }
    g_ZRLibraryRemoved = false;

    // An optional fake native may remain bound while its provider is paused.
    // Catch that error so no partial snapshot is published.
    Call_StartFunction(null, PublishBridge);
    if (Call_Finish() != SP_ERROR_NONE) {
        StopReporting();
    }
}

public void PublishBridge()
{
    ConVar signal = g_RoundEnded ? null : FindConVar(AGPB_ZR_ROSTER_CONVAR);
    if (signal == null) {
        SetAvailability(true);
        return;
    }
    if (GetFeatureStatus(FeatureType_Native, ZR_HUMAN_NATIVE) != FeatureStatus_Available
        || GetFeatureStatus(FeatureType_Native, ZR_ZOMBIE_NATIVE) != FeatureStatus_Available) {
        ClearRoster();
        SetAvailability(true);
        return;
    }

    if (g_RosterHeartbeat == 1000000) {
        g_RosterHeartbeat = 0;
    }
    char packet[16 + MAXPLAYERS * 16];
    int length = FormatEx(packet, sizeof(packet), "%d", ++g_RosterHeartbeat);
    for (int client = 1; client <= MaxClients; client++) {
        // ZR's role natives require a connected, living player.
        if (!IsClientInGame(client) || !IsPlayerAlive(client) || IsClientObserver(client)) {
            continue;
        }

        int userId = GetClientUserId(client);
        if (userId > 0) {
            bool human = ZR_IsClientHuman(client);
            bool zombie = ZR_IsClientZombie(client);
            if (human != zombie) {
                length += FormatEx(packet[length], sizeof(packet) - length, " %d %d", userId, human ? 1 : 2);
            }
        }
    }
    SetAvailability(true);
    signal.SetString(packet);
}

void SetAvailability(bool available)
{
    ConVar signal = FindConVar(AGPB_ZR_CONVAR);
    if (signal != null && signal.BoolValue != available) {
        signal.BoolValue = available;
    }
}

void ClearRoster()
{
    ConVar signal = FindConVar(AGPB_ZR_ROSTER_CONVAR);
    if (signal != null) {
        signal.SetString("");
    }
}

void StopReporting()
{
    SetAvailability(false);
    ClearRoster();
}
