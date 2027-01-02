// AgPB leased high-level agent intentions. MITNC-1.0-only.
// The LLM+harness owns the top-level goal while its lease is valid. SyPB-derived
// local navigation, combat and execution children carry it out with CUserCmd;
// local goal selection resumes when the lease ends. CS-EBOT's absolute process
// deadlines were compared; no engine-bot behavior core is used.
#include <tier1/strtools.h>
#include <cmath>
#include "plugin.h"
#include "bot.h"
#include "game_mode.h"
#include "waypoint.h"

extern CGlobalVars *gpGlobals;
extern unsigned int AgPB_MapSerial();

static void OnAgentCombatOverrideChanged( IConVar *var, const char *, float )
{
    if ( static_cast<ConVar *>( var )->GetBool() ) return;

    CAgPBManager &bots = AgPB_Bots();
    for ( int i = 0; i < bots.Count(); ++i )
        bots.Get( i )->ClearAgentIntent( "override-disabled" );
}

static ConVar agpb_agent_combat_override( "agpb_agent_combat_override", "0", FCVAR_GAMEDLL,
    "Allow a harness to override ZE waypoint goals.",
    OnAgentCombatOverrideChanged );

bool AgPB_AgentCombatOverrideEnabled()
{
    return agpb_agent_combat_override.GetBool();
}

bool CAgPB::SetAgentIntent( bool camp, int waypoint, float ttl, char *error, size_t maxlen )
{
    auto reject = [&]( const char *why ) {
        if ( error != NULL && maxlen != 0 ) Q_strncpy( error, why, (int)maxlen );
        return false;
    };
    if ( !AgPB_AgentCombatOverrideEnabled() ) return reject( "combat override disabled" );
    if ( gpGlobals == NULL || !std::isfinite( gpGlobals->curtime ) )
        return reject( "game time is unavailable" );
    UpdateAgentIntent( gpGlobals );
    if ( !m_bAutonomous ) return reject( "ZE autonomy is disabled; enable it explicitly first" );
    if ( !IsAlive() || m_pInfo == NULL ) return reject( "bot is not alive" );
    const AgPBZRRole role = AgPB_ZRRoleForUserId( m_pInfo->GetUserID() );
    if ( role == AgPBZRRole::Unknown ) return reject( "waiting for ZR identity" );
    if ( !std::isfinite( ttl ) || ttl < 0.5f || ttl > 30.0f )
        return reject( "TTL must be finite and within 0.5..30 seconds" );
    const AgPBPath *node = BotWaypoints().Get( waypoint );
    if ( node == NULL || !node->origin.IsValid() || !BotWaypoints().IsPassable( waypoint, WaypointTeam() ) )
        return reject( "waypoint is invalid or forbidden for this team" );
    const float deadline = gpGlobals->curtime + ttl;
    if ( !std::isfinite( deadline ) ) return reject( "lease deadline is invalid" );
    if ( m_AgentIntent.token != 0 && m_AgentIntent.camp == camp && m_AgentIntent.waypoint == waypoint &&
         m_Tasks.RenewDeadline( m_AgentIntent.token, deadline ) )
    {
        // A heartbeat preserves goal ownership, its route and any execution
        // child currently clearing the route for this exact lease.
        m_AgentIntent.deadline = deadline;
        Q_strncpy( m_AgentIntent.reason, "renewed", sizeof( m_AgentIntent.reason ) );
        return true;
    }
    ClearAgentIntent( "replaced" );
    if ( m_ZE.task != 0 )
    {
        // A short move/camp lease replaces the route, not completed gates.
        CUtlVector<int> passed;
        if ( role == AgPBZRRole::Human && m_ZE.role == role ) passed.Swap( m_ZE.escapeCrossings );
        ResetZE();
        passed.Swap( m_ZE.escapeCrossings );
    }
    ClearCombat( "agent-intent" );
    AgPBTask task;
    task.id = AgPBTaskId::AgentIntention;
    task.desire = AgPBTaskPriority::AgentIntention;
    task.waypoint = waypoint;
    task.deadline = deadline;
    task.canResume = true;
    m_AgentIntent.token = m_Tasks.Push( task );
    if ( m_AgentIntent.token == 0 ) return reject( "agent task was not retained" );
    m_AgentIntent.mapSerial = AgPB_MapSerial();
    m_AgentIntent.roundEpoch = AgPB_PurchaseRound().epoch;
    m_AgentIntent.waypoint = waypoint;
    m_AgentIntent.role = role;
    m_AgentIntent.deadline = deadline;
    m_AgentIntent.camp = camp;
    m_AgentIntent.arrived = false;
    Q_strncpy( m_AgentIntent.reason, "accepted", sizeof( m_AgentIntent.reason ) );
    RouteReport( "agent %s accepted: waypoint #%d token=%llu deadline=%.3f; local autonomy stays enabled",
        camp ? "camp" : "move", waypoint, (unsigned long long)m_AgentIntent.token, deadline );
    return true;
}

void CAgPB::ClearAgentIntent( const char *reason )
{
    const std::uint64_t token = m_AgentIntent.token;
    const AgPBTask current = m_Tasks.Current();
    const bool active = token != 0 && ( current.token == token || current.parentToken == token );
    const bool ownsRoute = token != 0 && m_uRouteTaskToken == token;
    const AgPBTask *breakable = m_Tasks.Find( AgPBTaskId::DestroyBreakable );
    const std::uint64_t childToken = token != 0 && breakable != NULL && breakable->parentToken == token ?
        breakable->token : 0;
    const bool ownsCombat = token != 0 && ( m_uCombatOwnerToken == token ||
        ( childToken != 0 && m_uCombatOwnerToken == childToken ) );
    AgentIntentState empty;
    Q_strncpy( empty.reason, reason != NULL ? reason : "cleared", sizeof( empty.reason ) );
    m_AgentIntent = empty;
    if ( token == 0 ) return;
    // Route and combat state belong to the exact lease or its execution child.
    // RemoveToken atomically removes any remaining child before local fallback.
    if ( ownsRoute ) ClearRoute();
    else if ( childToken != 0 && m_uBreakTaskToken == childToken ) ClearBreakable();
    if ( ownsRoute || ownsCombat ) ClearCombat( "agent-released" );
    m_Tasks.RemoveToken( token );
    if ( active || ownsRoute )
        m_flNextTaskPlan = gpGlobals != NULL ? gpGlobals->curtime : 0.0f;
    RouteReport( "agent intention released: %s token=%llu; local task=%s",
        m_AgentIntent.reason, (unsigned long long)token, AgPBTaskName( m_Tasks.Current().id ) );
}

void CAgPB::UpdateAgentIntent( CGlobalVars *globals )
{
    if ( m_AgentIntent.token == 0 ) return;
    if ( !AgPB_AgentCombatOverrideEnabled() )
    { ClearAgentIntent( "override-disabled" ); return; }
    if ( globals == NULL || !std::isfinite( globals->curtime ) )
    { ClearAgentIntent( "time-unavailable" ); return; }
    if ( !m_bAutonomous )
    { ClearAgentIntent( "local-mode-changed" ); return; }
    if ( !IsAlive() || m_pInfo == NULL || AgPB_ZRRoleForUserId( m_pInfo->GetUserID() ) != m_AgentIntent.role )
    { ClearAgentIntent( "bot-lifecycle" ); return; }
    if ( m_AgentIntent.mapSerial != AgPB_MapSerial() ||
         m_AgentIntent.roundEpoch != AgPB_PurchaseRound().epoch )
    { ClearAgentIntent( "scope-changed" ); return; }
    if ( !std::isfinite( m_AgentIntent.deadline ) || globals->curtime >= m_AgentIntent.deadline )
    { ClearAgentIntent( "expired" ); return; }
    const AgPBPath *node = BotWaypoints().Get( m_AgentIntent.waypoint );
    if ( node == NULL || !node->origin.IsValid() || !BotWaypoints().IsPassable( m_AgentIntent.waypoint, WaypointTeam() ) )
    { ClearAgentIntent( "waypoint-unavailable" ); return; }
    const AgPBTaskState state = m_Tasks.State( m_AgentIntent.token );
    if ( state == AgPBTaskState::Missing )
    { ClearAgentIntent( "task-ended" ); return; }
    // Suspended here means a child is executing for this same goal. Independent
    // local tasks cannot preempt it, so preserve arrival and route ownership.
}

void CAgPB::ReportAgentIntent() const
{
    const float now = gpGlobals != NULL ? gpGlobals->curtime : 0.0f;
    const AgPBTaskState taskState = m_Tasks.State( m_AgentIntent.token );
    const bool clearing = m_AgentIntent.token != 0 &&
        m_Tasks.Current().parentToken == m_AgentIntent.token;
    const char *state = m_AgentIntent.token == 0 ? "none" :
        now >= m_AgentIntent.deadline ? "expired" :
        clearing ? "clearing" :
        taskState == AgPBTaskState::Suspended ? "suspended" :
        taskState == AgPBTaskState::Missing ? "ended" :
        m_AgentIntent.arrived ? "camping" : "active";
    RouteReport( "agent v=1 userid=%d mapserial=%u round=%u lease-map=%u lease-round=%u token=%llu mode=%s wp=%d deadline=%.3f remaining=%.3f state=%s reason=%s auto=%d route-owner=%llu",
        m_pInfo != NULL ? m_pInfo->GetUserID() : -1, AgPB_MapSerial(), AgPB_PurchaseRound().epoch,
        m_AgentIntent.mapSerial, m_AgentIntent.roundEpoch, (unsigned long long)m_AgentIntent.token,
        m_AgentIntent.token == 0 ? "none" : m_AgentIntent.camp ? "camp" : "move", m_AgentIntent.waypoint,
        m_AgentIntent.deadline, m_AgentIntent.token != 0 ? MAX( 0.0f, m_AgentIntent.deadline - now ) : 0.0f,
        state, m_AgentIntent.reason, m_bAutonomous ? 1 : 0, (unsigned long long)m_uRouteTaskToken );
}
