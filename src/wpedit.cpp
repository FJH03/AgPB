/**
 * AgPB - 路点编辑器实现，见 wpedit.h。
 *
 * 这一层对应 EBot 的 Waypoint 编辑器（ToggleFlags / SetRadius /
 * CreateWaypointPath / Delete / CacheWaypoint / TeleportWaypoint /
 * NodesValid / GetWaypointInfo）和它那套 g_menus[] 路点菜单。
 * 普通模式菜单键位对照 SyPB（CCNHsK-Dev 和贡献者，MITNC-1.0）。
 * 输出字符串一律英文（SRCDS 控制台是 GBK，中文会乱码）。
 */

#include <tier1/strtools.h>
#include <trace.h>
#include <engine/IEngineTrace.h>
#include <ihandleentity.h>
#include <iserverunknown.h>
#include <cstdlib>

#include "plugin.h"
#include "bot.h"
#include "menu.h"
#include "waypoint.h"
#include "wpdraw.h"
#include "transport.h"
#include "wpedit.h"
#include "game_mode.h"

extern IVEngineServer *engine;
extern ICvar *icvar;
extern IEngineTrace *enginetrace;
extern IPlayerInfoManager *playerinfomanager;
extern IServerPluginHelpers *helpers;
extern IServerGameEnts *gameents;
extern CGlobalVars *gpGlobals;

// 绘制开关（EBot 的 ebot_show_waypoints 对应物）
ConVar agpb_wp_show( "agpb_wp_show", "0", FCVAR_GAMEDLL,
                     "Draw the waypoint graph with the debug overlay (0/1)." );
ConVar agpb_wp_labels( "agpb_wp_labels", "0", FCVAR_GAMEDLL,
                       "Draw the index number above every waypoint (0/1)." );
ConVar agpb_wp_alllinks( "agpb_wp_alllinks", "1", FCVAR_GAMEDLL,
                         "Draw every link (1) or only the nearest waypoint's links (0)." );
ConVar agpb_wp_thick( "agpb_wp_thick", "3", FCVAR_GAMEDLL,
                      "Overlay line thickness: how many offset passes to draw (1..5)." );
ConVar agpb_wp_xray( "agpb_wp_xray", "1", FCVAR_GAMEDLL,
                     "Draw the waypoint graph through walls (1/0)." );
// CS:S 站立跳跃高度 57（game/shared/cstrike/cs_gamemovement.cpp:723，蹲跳是 42）
ConVar agpb_wp_maxjump( "agpb_wp_maxjump", "57", FCVAR_GAMEDLL,
                        "Max height difference that still counts as reachable/jumpable "
                        "(CS:S standing jump = 57, duck jump = 42)." );
// 玩家体积用哪套：0 = 自动（CS:CZS 量真人碰撞盒 + sv_cs_use_legacy_viewvectors；
// CSS / CS:GO 编译期固定各自规格），1 = 强制老 CS:S（62/45），2 = 强制 CS:GO 风格（72/54）
ConVar agpb_wp_hullmode( "agpb_wp_hullmode", "0", FCVAR_GAMEDLL,
                         "Player hull for traces: 0=auto (target default), "
                         "1=CS:S (62/45), 2=CS:GO style (72/54)." );
static ConVar agpb_debug( "agpb_debug", "0", FCVAR_GAMEDLL,
                          "Draw the listen host's waypoint or observed bot's route diagnostics." );

// 起点的最大吸附距离（EBot 一律用 75）
#define AgPB_PICK_RANGE 75.0f

// 准星指向判定的水平角容差（EBot GetFacingIndex 的 range = 5.32）
#define AgPB_FACING_RANGE 6.0f

// ---------------------------------------------------------------------------
// 状态
// ---------------------------------------------------------------------------

AgPBWaypointEditor &BotWaypointEditor()
{
	static AgPBWaypointEditor s_Editor;
	return s_Editor;
}

AgPBWaypointEditor::AgPBWaypointEditor()
{
	bShow = false;
	bLabels = false;
	bAllLinks = true;

	iCache = -1;
	iNearest = -1;
	iFacing = -1;

	vHostOrigin = Vector( 0.0f, 0.0f, 0.0f );
	vHostEye = Vector( 0.0f, 0.0f, 0.0f );
	angHostView = QAngle( 0.0f, 0.0f, 0.0f );

	bHostValid = false;
}

/** 输出：优先打到客户端控制台（listen server 上就是房主自己）。 */
static void PrintTo( edict_t *pClient, const char *pszFormat, ... )
{
	char szText[512];
	va_list args;

	va_start( args, pszFormat );
	V_vsnprintf( szText, sizeof( szText ), pszFormat, args );
	va_end( args );

	if ( pClient != NULL && engine != NULL )
		engine->ClientPrintf( pClient, szText );
	else
		META_CONPRINTF( "[AgPB] %s", szText );
}

edict_t *AgPB_FindHost()
{
	if ( engine == NULL || playerinfomanager == NULL || gpGlobals == NULL )
		return NULL;

	for ( int i = 1; i <= gpGlobals->maxClients; ++i )
	{
		edict_t *pEdict = engine->PEntityOfEntIndex( i );

		if ( pEdict == NULL || pEdict->IsFree() )
			continue;

		IPlayerInfo *pInfo = playerinfomanager->GetPlayerInfo( pEdict );

		if ( pInfo == NULL || pInfo->IsFakeClient() )
			continue;

		return pEdict;
	}

	return NULL;
}

/** CBaseEntity*（公开头文件里只有前置声明，当不透明指针用）。 */
static void *EdictNetVarBase( edict_t *pEdict )
{
	if ( pEdict == NULL )
		return NULL;

	IServerUnknown *pUnk = pEdict->GetUnknown();

	if ( pUnk == NULL )
		return NULL;

	return (void *)pUnk->GetBaseEntity();
}

/** 读一个"元素型"字段（m_angEyeAngles[1] 这种），走引擎自己的 proxy。 */
static float ReadHostFloat( edict_t *pEdict, const void *pBase, const char *pszName, float flDefault )
{
	const CNetVarTable *pTable = BotNetVarRegistry().GetForEdict( pEdict );

	if ( pTable == NULL )
		return flDefault;

	const BotNetVar *pVar = pTable->Find( pszName );

	if ( pVar == NULL )
		return flDefault;

	DVariant out;
	out.m_Float = flDefault;

	NetVar_CallProxy( *pVar, pBase, 0, 0, &out );

	return out.m_Float;
}

// ---------------------------------------------------------------------------
// 刷新房主状态
// ---------------------------------------------------------------------------

static bool EditorWaypointOrigin( int index, Vector &origin )
{
	const AgPBPath *point = BotWaypoints().Get( index );
	if ( point == NULL ) return false;
	if ( ( point->flags & AgPB_WP_TRANSPORT ) != 0 )
		return AgPB_TransportAnchor( AgPB_Bots().EngineContext(), index, origin );
	origin = point->origin;
	return origin.IsValid();
}

void AgPB_RefreshHost()
{
	AgPBWaypointEditor &ed = BotWaypointEditor();
	CAgPBWaypoints &wp = BotWaypoints();

	ed.iNearest = -1;
	ed.iFacing = -1;
	ed.bHostValid = false;

	edict_t *pHost = AgPB_FindHost();

	if ( pHost == NULL || playerinfomanager == NULL )
		return;

	IPlayerInfo *pInfo = playerinfomanager->GetPlayerInfo( pHost );

	if ( pInfo == NULL )
		return;

	ed.vHostOrigin = pInfo->GetAbsOrigin();

	// 视角优先读 m_angEyeAngles[0..1]（实测 +6984/+6988，跟随 CUserCmd），
	// 读不到才退回 GetAbsAngles()（那是身体朝向，不是视线）。
	QAngle angView = pInfo->GetAbsAngles();
	Vector vViewOfs( 0.0f, 0.0f, 64.0f );

	void *pBase = EdictNetVarBase( pHost );

	if ( pBase != NULL )
	{
		const float flPitch = ReadHostFloat( pHost, pBase, "m_angEyeAngles[0]", angView.x );
		const float flYaw   = ReadHostFloat( pHost, pBase, "m_angEyeAngles[1]", angView.y );

		angView = QAngle( flPitch, flYaw, 0.0f );

		vViewOfs.x = ReadHostFloat( pHost, pBase, "m_vecViewOffset[0]", 0.0f );
		vViewOfs.y = ReadHostFloat( pHost, pBase, "m_vecViewOffset[1]", 0.0f );
		vViewOfs.z = ReadHostFloat( pHost, pBase, "m_vecViewOffset[2]", 64.0f );
	}

	ed.angHostView = angView;
	ed.vHostEye = ed.vHostOrigin + vViewOfs;
	ed.bHostValid = true;

	ed.displayOrigins.SetCount( wp.Count() );
	if ( wp.Count() <= 0 )
		return;

	float nearestDistanceSq = AgPB_PICK_RANGE * AgPB_PICK_RANGE;
	for ( int i = 0; i < wp.Count(); ++i )
	{
		Vector &origin = ed.displayOrigins[i];
		if ( !EditorWaypointOrigin( i, origin ) )
		{
			origin.Invalidate();
			continue;
		}
		const float distanceSq = ( origin - ed.vHostOrigin ).LengthSqr();
		if ( distanceSq < nearestDistanceSq || ( ed.iNearest < 0 && distanceSq == nearestDistanceSq ) )
		{
			ed.iNearest = i;
			nearestDistanceSq = distanceSq;
		}
	}

	// Pick the displayed foot-origin pillar in full 3D, not its floor point.
	// Xray selection follows xray drawing; normal mode still requires LOS.
	Vector forward; AngleVectors( angView, &forward ); VectorNormalize( forward );
	int iBest = -1;
	float bestError = tanf( DEG2RAD( AgPB_FACING_RANGE ) );
	float bestDepth = 4096.0f;
	const float flat = forward.x * forward.x + forward.y * forward.y;
	for ( int i = 0; i < wp.Count(); ++i )
	{
		const AgPBPath *pPath = wp.Get( i );
		if ( pPath == NULL || i == ed.iNearest || !ed.displayOrigins[i].IsValid() ) continue;
		const float height = ( pPath->flags & AgPB_WP_CROUCH ) != 0 ? AgPB_HullDuckHeight() : AgPB_HullStandHeight();
		const Vector offset = ed.displayOrigins[i] - ed.vHostEye;
		const float along = flat > 0.00001f ?
			( offset.x * forward.x + offset.y * forward.y ) / flat :
			DotProduct( offset + Vector( 0, 0, height * 0.5f ), forward );
		Vector point = ed.displayOrigins[i];
		point.z = clamp( ed.vHostEye.z + forward.z * along, point.z + 2.0f, point.z + height );
		const Vector delta = point - ed.vHostEye;
		const float depth = DotProduct( delta, forward );
		if ( depth <= 1.0f || delta.LengthSqr() > 4096.0f * 4096.0f ) continue;
		const float error = ( delta - forward * depth ).Length() / depth;
		if ( error > bestError + 0.00001f ||
		     ( fabsf( error - bestError ) <= 0.00001f && depth >= bestDepth ) ) continue;
		if ( !agpb_wp_xray.GetBool() && !AgPB_TraceClear( ed.vHostEye, point, pHost ) ) continue;
		iBest = i; bestError = error; bestDepth = depth;
	}

	ed.iFacing = iBest;
}

void AgPB_EditorFrame()
{
	AgPBWaypointEditor &ed = BotWaypointEditor();

	ed.bShow = agpb_wp_show.GetBool();
	ed.bLabels = agpb_wp_labels.GetBool();
	ed.bAllLinks = agpb_wp_alllinks.GetBool();

	const bool debug = agpb_debug.GetBool() && AgPB_DrawAvailable() &&
		engine != NULL && !engine->IsDedicatedServer();
	if ( !ed.bShow && !debug )
		return;

	edict_t *pHost = AgPB_FindHost();
	if ( pHost == NULL )
		return;

	if ( ed.bShow || !AgPB_IsInfectionMode( AgPB_GameMode() ) )
		AgPB_RefreshHost();
	if ( ed.bShow )
		AgPB_DrawWaypoints( pHost );
	if ( debug )
		AgPB_DrawMenuDebug( pHost );
}

int AgPB_EditTargetWaypoint()
{
	AgPBWaypointEditor &ed = BotWaypointEditor();

	if ( BotWaypoints().IsValid( ed.iFacing ) )
		return ed.iFacing;

	return ed.iCache;
}

// ---------------------------------------------------------------------------
// 动作
// ---------------------------------------------------------------------------

void AgPB_EditToggleShow( edict_t *pClient )
{
	const bool bNew = !agpb_wp_show.GetBool();

	agpb_wp_show.SetValue( bNew ? 1 : 0 );
	BotWaypointEditor().bShow = bNew;

	PrintTo( pClient, "waypoint drawing %s\n", bNew ? "ON" : "OFF" );
}

void AgPB_EditToggleLabels( edict_t *pClient )
{
	const bool bNew = !agpb_wp_labels.GetBool();

	agpb_wp_labels.SetValue( bNew ? 1 : 0 );
	BotWaypointEditor().bLabels = bNew;

	PrintTo( pClient, "waypoint index labels %s\n", bNew ? "ON" : "OFF" );
}

void AgPB_EditToggleAllLinks( edict_t *pClient )
{
	AgPBWaypointEditor &ed = BotWaypointEditor();
	const bool bNew = !ed.bAllLinks;

	agpb_wp_alllinks.SetValue( bNew ? 1 : 0 );
	ed.bAllLinks = bNew;

	PrintTo( pClient, "drawing %s links\n", bNew ? "ALL" : "nearest-only" );
}

/**
 * 加点后的默认到达半径（自动算已删，这里固定）：
 *   精确到达类（AVOID / LADDER / GOAL / RESCUE / CROUCH）→ 0
 *   CAMP → 32；JUMP 起跳点 → 4；其它（普通 / T / CT）→ 64
 * 之后用 `agpb_wp_radius` 手调。
 */
void AgPB_EditApplyDefaultRadius( int iIndex )
{
	AgPBPath *pPath = BotWaypoints().GetMutable( iIndex );

	if ( pPath == NULL )
		return;

	if ( pPath->flags & ( AgPB_WP_AVOID | AgPB_WP_LADDER | AgPB_WP_GOAL |
	                      AgPB_WP_RESCUE | AgPB_WP_CROUCH ) )
		pPath->radius = 0;
	else if ( pPath->flags & AgPB_WP_CAMP )
		pPath->radius = 32;
	else if ( pPath->flags & AgPB_WP_JUMP )
		pPath->radius = 4;
	else
		pPath->radius = 64;
}

void AgPB_EditCache( edict_t *pClient )
{
	AgPBWaypointEditor &ed = BotWaypointEditor();
	CAgPBWaypoints &wp = BotWaypoints();

	AgPB_RefreshHost();

	if ( !wp.IsValid( ed.iNearest ) )
	{
		ed.iCache = -1;
		PrintTo( pClient, "cache cleared (no available waypoint within %.0f units)\n", AgPB_PICK_RANGE );
		return;
	}

	ed.iCache = ed.iNearest;

	const Vector &origin = ed.displayOrigins[ed.iCache];

	PrintTo( pClient, "cached waypoint #%d (%.0f %.0f %.0f)\n",
	         ed.iCache, origin.x, origin.y, origin.z );
}

void AgPB_EditAddType( edict_t *pClient, unsigned int uFlags, const char *pszTypeName )
{
	AgPBWaypointEditor &ed = BotWaypointEditor();
	CAgPBWaypoints &wp = BotWaypoints();

	AgPB_RefreshHost();

	if ( !ed.bHostValid )
	{
		PrintTo( pClient, "no human player to take a position from\n" );
		return;
	}

	const int iIndex = wp.Add( ed.vHostOrigin, uFlags );

	if ( iIndex < 0 )
	{
		PrintTo( pClient, "add failed: %s\n", wp.Status() );
		return;
	}

	// 到达半径：固定默认值（Normal/T/CT/Rescue = 64，Camp = 32，Avoid = 0），要改用手调
	AgPB_EditApplyDefaultRadius( iIndex );

	char szFlags[192];
	AgPB_WaypointFlagsString( wp.Get( iIndex )->flags, szFlags, sizeof( szFlags ) );

	PrintTo( pClient, "waypoint #%d added (%s, flags=%s, r=%d) at %.0f %.0f %.0f\n",
	         iIndex,
	         ( pszTypeName != NULL ) ? pszTypeName : "normal",
	         szFlags,
	         (int)wp.Get( iIndex )->radius,
	         ed.vHostOrigin.x, ed.vHostOrigin.y, ed.vHostOrigin.z );

	ed.iNearest = iIndex;
}

void AgPB_EditDeleteNearest( edict_t *pClient )
{
	AgPBWaypointEditor &ed = BotWaypointEditor();
	CAgPBWaypoints &wp = BotWaypoints();

	AgPB_RefreshHost();

	if ( !wp.IsValid( ed.iNearest ) )
	{
		PrintTo( pClient, "no waypoint within %.0f units to delete\n", AgPB_PICK_RANGE );
		return;
	}

	const int iIndex = ed.iNearest;
	const Vector vOrigin = wp.Get( iIndex )->origin;

	wp.Delete( iIndex );

	ed.iNearest = -1;

	if ( ed.iCache == iIndex )
		ed.iCache = -1;
	else if ( ed.iCache > iIndex )
		--ed.iCache;

	PrintTo( pClient, "waypoint #%d deleted (%.0f %.0f %.0f); %d left, %d link(s)\n",
	         iIndex, vOrigin.x, vOrigin.y, vOrigin.z, wp.Count(), wp.LinkCount() );
}

void AgPB_EditConnect( edict_t *pClient, int iMode )
{
	CAgPBWaypoints &wp = BotWaypoints();
	AgPBWaypointEditor &ed = BotWaypointEditor();

	AgPB_RefreshHost();

	const int iFrom = ed.iNearest;

	if ( !wp.IsValid( iFrom ) )
	{
		PrintTo( pClient, "no waypoint within %.0f units to start from\n", AgPB_PICK_RANGE );
		return;
	}

	const int iTo = AgPB_EditTargetWaypoint();

	if ( !wp.IsValid( iTo ) )
	{
		PrintTo( pClient, "no target waypoint (aim at one, or agpb_wp_cache first)\n" );
		return;
	}

	if ( iTo == iFrom )
	{
		PrintTo( pClient, "cannot connect waypoint #%d to itself\n", iFrom );
		return;
	}

	const char *pszMode = "bothways";
	unsigned int uFlags = 0;
	bool bAdded = false;

	switch ( iMode )
	{
		case 0:
			pszMode = "outgoing";
			bAdded = wp.AddLinkDirected( iFrom, iTo, 0 );
			break;

		case 1:
			pszMode = "incoming";
			bAdded = wp.AddLinkDirected( iTo, iFrom, 0 );
			break;

		case 3:
			pszMode = "jump";
			uFlags = AgPB_PATH_JUMP;
			bAdded = wp.AddLinkDirected( iFrom, iTo, uFlags );

			// 照 EBot 的 AddPath(type=1)：起跳那侧的点也打上 JUMP，
			// 并把它的半径压到 4 —— 机器人得先走到起跳点上再起跳。
			if ( AgPBPath *pFromPath = wp.GetMutable( iFrom ) )
			{
				pFromPath->flags |= AgPB_WP_JUMP;
				pFromPath->radius = 4;
			}
			break;

		case 4:
			pszMode = "boost";
			uFlags = AgPB_PATH_DOUBLE;
			bAdded = wp.AddLinkDirected( iFrom, iTo, uFlags );
			break;

		case 5:
			pszMode = "visible";
			uFlags = AgPB_PATH_VISIBLE;
			bAdded = wp.AddLinkDirected( iFrom, iTo, uFlags );
			break;

		default:
			pszMode = "bothways";
			bAdded = wp.AddLink( iFrom, iTo, 0 );
			break;
	}

	PrintTo( pClient, "%s link %d <-> %d (%s, flags=0x%X); %d link(s) total\n",
	         pszMode, iFrom, iTo, bAdded ? "added" : "updated", uFlags, wp.LinkCount() );
}

void AgPB_EditCut( edict_t *pClient )
{
	CAgPBWaypoints &wp = BotWaypoints();
	AgPBWaypointEditor &ed = BotWaypointEditor();

	AgPB_RefreshHost();

	const int iFrom = ed.iNearest;
	const int iTo = AgPB_EditTargetWaypoint();

	if ( !wp.IsValid( iFrom ) || !wp.IsValid( iTo ) )
	{
		PrintTo( pClient, "need a waypoint under you and a target (aim or cache)\n" );
		return;
	}

	const bool bRemoved = wp.RemoveLink( iFrom, iTo );

	PrintTo( pClient, "unlink %d <-> %d: %s; %d link(s) left\n",
	         iFrom, iTo, bRemoved ? "ok" : "not connected", wp.LinkCount() );
}

void AgPB_EditSetRadius( edict_t *pClient, int iRadius )
{
	CAgPBWaypoints &wp = BotWaypoints();
	AgPBWaypointEditor &ed = BotWaypointEditor();

	AgPB_RefreshHost();

	AgPBPath *pPath = wp.GetMutable( ed.iNearest );

	if ( pPath == NULL )
	{
		PrintTo( pClient, "no waypoint within %.0f units\n", AgPB_PICK_RANGE );
		return;
	}

	if ( iRadius < 0 )
		iRadius = 0;

	if ( iRadius > 255 )
		iRadius = 255;

	pPath->radius = (unsigned char)iRadius;

	PrintTo( pClient, "waypoint #%d radius = %d\n", ed.iNearest, iRadius );
}

void AgPB_EditToggleFlag( edict_t *pClient, unsigned int uFlag, const char *pszFlagName )
{
	if ( ( uFlag & AgPB_WP_TRANSPORT ) != 0 )
	{
		PrintTo( pClient, "TRANSPORT requires a matching binding from an explicit waypoint plan\n" );
		return;
	}
	CAgPBWaypoints &wp = BotWaypoints();
	AgPBWaypointEditor &ed = BotWaypointEditor();

	AgPB_RefreshHost();

	AgPBPath *pPath = wp.GetMutable( ed.iNearest );

	if ( pPath == NULL )
	{
		PrintTo( pClient, "no waypoint within %.0f units\n", AgPB_PICK_RANGE );
		return;
	}

	if ( ( uFlag & AgPB_WP_HELICOPTER ) != 0 && ( pPath->flags & AgPB_WP_HELICOPTER ) == 0 &&
	     wp.GetTransport( ed.iNearest ) == NULL )
	{
		PrintTo( pClient, "HELICOPTER requires a bound TRANSPORT waypoint\n" );
		return;
	}

	if ( ( pPath->flags & uFlag ) != 0 )
		pPath->flags &= ~uFlag;
	else
		pPath->flags |= uFlag;

	char szFlags[192];
	AgPB_WaypointFlagsString( pPath->flags, szFlags, sizeof( szFlags ) );

	PrintTo( pClient, "waypoint #%d flag %s %s; flags now: %s\n",
	         ed.iNearest,
	         ( pszFlagName != NULL ) ? pszFlagName : "?",
	         ( ( pPath->flags & uFlag ) != 0 ) ? "ON" : "OFF",
	         szFlags );
}

void AgPB_EditClearFlags( edict_t *pClient )
{
	CAgPBWaypoints &wp = BotWaypoints();
	AgPBWaypointEditor &ed = BotWaypointEditor();

	AgPB_RefreshHost();

	AgPBPath *pPath = wp.GetMutable( ed.iNearest );

	if ( pPath == NULL )
	{
		PrintTo( pClient, "no waypoint within %.0f units\n", AgPB_PICK_RANGE );
		return;
	}

	const unsigned int preservedFlags = ( pPath->flags & AgPB_WP_TRANSPORT ) != 0
		? AgPB_WP_TRANSPORT | AgPB_WP_HELICOPTER : 0;
	pPath->flags &= preservedFlags;

	PrintTo( pClient, pPath->flags != 0 ? "waypoint #%d editable flags cleared\n" :
		"waypoint #%d flags cleared\n", ed.iNearest );
}

void AgPB_EditTeleport( edict_t *pClient, int iIndex )
{
	CAgPBWaypoints &wp = BotWaypoints();

	edict_t *pHost = ( pClient != NULL ) ? pClient : AgPB_FindHost();

	if ( pHost == NULL )
	{
		PrintTo( pClient, "no human player to teleport\n" );
		return;
	}

	if ( !wp.IsValid( iIndex ) )
	{
		PrintTo( pClient, "invalid waypoint index %d (%d total)\n", iIndex, wp.Count() );
		return;
	}

	Vector origin;
	if ( !EditorWaypointOrigin( iIndex, origin ) )
	{
		PrintTo( pClient, "waypoint #%d unavailable (missing transport or position)\n", iIndex );
		return;
	}

	// setpos 是**客户端**命令（CS:S 里受 sv_cheats 限制）：
	// 走 IVEngineServer::ClientCommand（stuffcmd）发给客户端执行。
	if ( engine != NULL )
	{
		engine->ClientCommand( pHost, "setpos %f %f %f",
		                       origin.x, origin.y, origin.z );
	}

	PrintTo( pClient, "teleport to #%d requested (needs sv_cheats 1)\n", iIndex );
}

void AgPB_EditToggleNoclip( edict_t *pClient )
{
	edict_t *pHost = ( pClient != NULL ) ? pClient : AgPB_FindHost();

	if ( pHost == NULL )
	{
		PrintTo( pClient, "no human player\n" );
		return;
	}

	// noclip 是服务端命令：用 IServerPluginHelpers 在服务端本地执行，
	// 不用 IVEngineServer::ClientCommand（那是 stuffcmd，见 PROGRESS.md 问题 2）。
	if ( helpers != NULL )
		helpers->ClientCommand( pHost, "noclip" );

	PrintTo( pClient, "noclip toggled (needs sv_cheats 1)\n" );
}

bool AgPB_EditCheck( edict_t *pClient )
{
	CAgPBWaypoints &wp = BotWaypoints();

	const int nCount = wp.Count();
	int nErrors = 0;
	int nIsolated = 0;
	int nReported = 0;

	for ( int i = 0; i < nCount; ++i )
	{
		const AgPBPath *pPath = wp.Get( i );

		if ( pPath == NULL )
			continue;

		int nOut = 0;
		bool bSelf = false;
		bool bOutOfRange = false;

		for ( int s = 0; s < AgPB_WP_MAX_PATH_INDEX; ++s )
		{
			const int iTo = pPath->index[s];

			if ( iTo < 0 )
				continue;

			if ( iTo == i )
			{
				bSelf = true;
				continue;
			}

			if ( iTo >= nCount )
			{
				bOutOfRange = true;
				continue;
			}

			++nOut;
		}

		bool bHasIn = false;

		if ( nOut == 0 )
		{
			for ( int j = 0; j < nCount && !bHasIn; ++j )
			{
				if ( j == i )
					continue;

				const AgPBPath *pOther = wp.Get( j );

				if ( pOther == NULL )
					continue;

				for ( int s = 0; s < AgPB_WP_MAX_PATH_INDEX; ++s )
				{
					if ( pOther->index[s] == i )
					{
						bHasIn = true;
						break;
					}
				}
			}
		}

		if ( bOutOfRange )
		{
			++nErrors;

			if ( nReported++ < 10 )
				PrintTo( pClient, "  error: #%d has an out-of-range link index\n", i );
		}

		if ( bSelf )
		{
			++nErrors;

			if ( nReported++ < 10 )
				PrintTo( pClient, "  error: #%d links to itself\n", i );
		}

		if ( nOut == 0 && !bHasIn )
		{
			++nIsolated;

			if ( nReported++ < 10 )
				PrintTo( pClient, "  warning: #%d is isolated (no links at all)\n", i );
		}
	}

	// 几何检查：逐条有向边判"要不要跳"，与标志对不上就报出来。
	// 注意：这里**只提示、不改数据** —— 跳跃标志一律由人手工决定
	// （连边用 jump 模式，或 agpb_wp_link ... 1）。
	edict_t *pHost = AgPB_FindHost();
	int nNeedJump = 0;
	int nStaleJump = 0;

	for ( int i = 0; i < nCount; ++i )
	{
		const AgPBPath *pA = wp.Get( i );

		if ( pA == NULL )
			continue;

		for ( int s = 0; s < AgPB_WP_MAX_PATH_INDEX; ++s )
		{
			const int iTo = pA->index[s];

			if ( !wp.IsValid( iTo ) || iTo == i )
				continue;

			// 双向边只报一次（正反两条是同一个物理连接）
			if ( i > iTo && wp.IsConnected( iTo, i ) )
				continue;

			const AgPBPath *pB = wp.Get( iTo );
			const bool bNeeds = wp.MustJump( pA->origin, pB->origin, pHost );
			const bool bHas = ( pA->connectionFlags[s] & AgPB_PATH_JUMP ) != 0;

			if ( bNeeds && !bHas )
			{
				++nNeedJump;

				if ( nReported++ < 10 )
				{
					PrintTo( pClient, "  hint: edge %d -> %d looks like it needs a jump (PATH_JUMP missing)\n",
					         i, iTo );
				}
			}
			else if ( !bNeeds && bHas )
			{
				++nStaleJump;
			}
		}
	}

	PrintTo( pClient, "check done: %d waypoint(s), %d link(s) | %d error(s), %d isolated\n",
	         nCount, wp.LinkCount(), nErrors, nIsolated );
	PrintTo( pClient, "geometry: %d edge(s) look like they need a jump, %d edge(s) carry a needless jump flag\n",
	         nNeedJump, nStaleJump );

	if ( nCount > 0 && nErrors == 0 && nIsolated == 0 && nNeedJump == 0 )
		PrintTo( pClient, "graph looks fine\n" );

	// Geometry hints are advisory. Only structural failures block checked saves.
	return nCount > 0 && nErrors == 0 && nIsolated == 0;
}

void AgPB_EditStats( edict_t *pClient )
{
	CAgPBWaypoints &wp = BotWaypoints();

	const int nCount = wp.Count();

	int nT = 0, nCT = 0, nGoal = 0, nRescue = 0, nCamp = 0, nSniper = 0;
	int nAvoid = 0, nUseButton = 0, nLadder = 0, nCrouch = 0, nJump = 0;
	int nLift = 0, nFallCheck = 0, nFallRisk = 0;

	for ( int i = 0; i < nCount; ++i )
	{
		const AgPBPath *pPath = wp.Get( i );

		if ( pPath == NULL )
			continue;

		const unsigned int f = pPath->flags;

		if ( f & AgPB_WP_TERRORIST ) ++nT;
		if ( f & AgPB_WP_COUNTER )   ++nCT;
		if ( f & AgPB_WP_GOAL )      ++nGoal;
		if ( f & AgPB_WP_RESCUE )    ++nRescue;
		if ( f & AgPB_WP_CAMP )      ++nCamp;
		if ( f & AgPB_WP_SNIPER )    ++nSniper;
		if ( f & AgPB_WP_AVOID )     ++nAvoid;
		if ( f & AgPB_WP_USEBUTTON ) ++nUseButton;
		if ( f & AgPB_WP_LADDER )    ++nLadder;
		if ( f & AgPB_WP_CROUCH )    ++nCrouch;
		if ( f & AgPB_WP_JUMP )      ++nJump;
		if ( f & AgPB_WP_LIFT )      ++nLift;
		if ( f & AgPB_WP_FALLCHECK ) ++nFallCheck;
		if ( f & AgPB_WP_FALLRISK )  ++nFallRisk;
	}

	int nJumpLinks = 0, nBoostLinks = 0, nVisibleLinks = 0;
	int nDirected = 0, nPaired = 0;

	for ( int i = 0; i < nCount; ++i )
	{
		const AgPBPath *pPath = wp.Get( i );

		if ( pPath == NULL )
			continue;

		for ( int s = 0; s < AgPB_WP_MAX_PATH_INDEX; ++s )
		{
			const int iTo = pPath->index[s];

			if ( iTo < 0 )
				continue;

			++nDirected;

			if ( wp.IsConnected( iTo, i ) )
				++nPaired;

			if ( pPath->connectionFlags[s] & AgPB_PATH_JUMP )    ++nJumpLinks;
			if ( pPath->connectionFlags[s] & AgPB_PATH_DOUBLE )  ++nBoostLinks;
			if ( pPath->connectionFlags[s] & AgPB_PATH_VISIBLE ) ++nVisibleLinks;
		}
	}

	PrintTo( pClient, "map=%s file=%s | %s\n", wp.MapName(), wp.FileName(), wp.Status() );
	PrintTo( pClient, "waypoints: %d  links: %d (one-way: %d)\n",
	         nCount, wp.LinkCount(), nDirected - nPaired );
	PrintTo( pClient, "T=%d CT=%d GOAL=%d RESCUE=%d CAMP=%d SNIPER=%d\n",
	         nT, nCT, nGoal, nRescue, nCamp, nSniper );
	PrintTo( pClient, "AVOID=%d USEBUTTON=%d LADDER=%d CROUCH=%d JUMP=%d LIFT=%d FALLCHECK=%d FALLRISK=%d\n",
	         nAvoid, nUseButton, nLadder, nCrouch, nJump, nLift, nFallCheck, nFallRisk );
	PrintTo( pClient, "link flags: jump=%d boost=%d visible=%d\n",
	         nJumpLinks, nBoostLinks, nVisibleLinks );
}

// ---------------------------------------------------------------------------
// 菜单
// ---------------------------------------------------------------------------

enum WaypointMenuAction
{
	BackToWaypoints = -1,
	BackToWaypointPage2 = -2,
	BackToWaypointTools = -3,
	OpenFlagsPage1 = -4,
	OpenFlagsPage2 = -5,
	OpenFlagsPage3 = -6,
	ClearWaypointFlags = -7,
	ToggleHelicopter = -8,
};

static const char *const s_WeaponModeLabels[] = {
	"仅匕首", "仅手枪", "仅霰弹枪", "仅冲锋枪和机枪", "仅步枪", "仅狙击枪", "全部武器",
};

static void EditSaveWaypoints( edict_t *client, bool check )
{
	if ( check && !AgPB_EditCheck( client ) )
	{
		PrintTo( client, "waypoints not saved: fix graph errors or use Save without checking\n" );
		return;
	}

	CAgPBWaypoints &wp = BotWaypoints();
	const bool saved = wp.Save();
	PrintTo( client, saved ? "waypoints saved: %s\n" : "waypoint save failed: %s\n", wp.Status() );
}

/** 菜单抬头那行：把"现在会操作哪几个点"摊开写，打点时不用猜。 */
static void BuildContextMessage( char *pszOut, int iMaxLen )
{
	AgPBWaypointEditor &ed = BotWaypointEditor();
	CAgPBWaypoints &wp = BotWaypoints();

	char szFlags[192];
	Q_strncpy( szFlags, "无", sizeof( szFlags ) );

	char szNear[24];
	char szFacing[24];
	char szCache[24];

	Q_strncpy( szNear, "无", sizeof( szNear ) );
	Q_strncpy( szFacing, "无", sizeof( szFacing ) );
	Q_strncpy( szCache, "无", sizeof( szCache ) );

	int iRadius = 0;

	if ( wp.IsValid( ed.iNearest ) )
	{
		const AgPBPath *pPath = wp.Get( ed.iNearest );

		AgPB_WaypointFlagsString( pPath->flags, szFlags, sizeof( szFlags ) );

		// 公共的名字表是给控制台用的（英文），HUD 这边把它汉化一下
		if ( Q_stricmp( szFlags, "none" ) == 0 )
			Q_strncpy( szFlags, "无", sizeof( szFlags ) );

		iRadius = pPath->radius;

		Q_snprintf( szNear, sizeof( szNear ), "%d", ed.iNearest );
	}

	if ( wp.IsValid( ed.iFacing ) )
		Q_snprintf( szFacing, sizeof( szFacing ), "%d", ed.iFacing );

	if ( wp.IsValid( ed.iCache ) )
	{
		const bool available = ed.bHostValid && ed.displayOrigins[ed.iCache].IsValid();
		Q_snprintf( szCache, sizeof( szCache ), available ? "%d" : "%d（暂不可用）", ed.iCache );
	}

	const AgPBGameMode mode = AgPB_GameMode();
	const char *pszMode = mode == AgPB_MODE_NORMAL ? "普通" : AgPB_GameModeName( mode );
	Q_snprintf( pszOut, iMaxLen,
	            "%d 个路点 | 模式 %s | 最近 %s (半径 %d %s) | 指向 %s | 缓存 %s",
	            wp.Count(), pszMode,
	            szNear, iRadius, szFlags, szFacing, szCache );
}

void AgPB_OpenMenu( edict_t *pClient, int iMenuId )
{
	if ( !AgPB_IsMenuHost( pClient ) )
		return;

	AgPB_RefreshHost();

	CAgPBMenu menu;
	char szContext[256];
	const bool infection = AgPB_IsInfectionMode( AgPB_GameMode() );

	BuildContextMessage( szContext, sizeof( szContext ) );

	switch ( iMenuId )
	{
		case AgPB_MENU_MAIN:
		{
			menu.Reset( "AgPB 主菜单" );
			menu.AddItem( "机器人管理", 1 );
			menu.AddItem( "功能...", 2 );
			menu.AddItem( "填满服务器", 3 );
			menu.AddItem( "结束回合", 4 );
			break;
		}

		case AgPB_MENU_FEATURES:
			menu.Reset( "AgPB 功能" );
			menu.AddItem( "武器模式...", 1 );
			menu.AddItem( "路点菜单", 2 );
			menu.AddItem( "选择性格...", 3 );
			menu.AddItem( "调试模式开关", 4 );
			if ( !infection )
				menu.AddItem( "机器人指令...", 5 );
			break;

		case AgPB_MENU_BOT_WEAPONS:
			menu.Reset( "机器人武器模式", s_WeaponModeLabels[AgPBWeaponSelect::GetWeaponMode() - 1] );
			for ( int i = 0; i < ARRAYSIZE( s_WeaponModeLabels ); ++i )
				menu.AddItem( s_WeaponModeLabels[i], i + 1 );
			break;

		case AgPB_MENU_BOT_COMMANDS:
			menu.Reset( "机器人指令" );
			menu.SetItem( 3, "请队友丢下 C4", 3 );
			menu.SetItem( 4, "请队友丢下主武器", 4 );
			break;

		case AgPB_MENU_WP_MAIN:
		{
			menu.Reset( "路点操作 (1/2)", szContext );
			menu.AddItem( "显示/隐藏 路点", 1 );
			menu.AddItem( "记住当前点(缓存)", 2 );
			menu.AddItem( "创建连线...", 3 );
			menu.AddItem( "删除连线(到目标)", 4 );
			menu.AddItem( "添加路点...", 5 );
			menu.AddItem( "删除路点(最近那个)", 6 );
			menu.SetItem( 8, "设置半径...", 8 );
			menu.SetItem( 9, "下一页...", 9 );
			break;
		}

		case AgPB_MENU_WP_PAGE2:
		{
			menu.Reset( "路点操作 (2/2)", szContext );
			menu.AddItem( "路点统计", 1 );
			menu.AddItem( "编辑辅助...", 2 );
			menu.AddItem( "设置标志...", 3 );
			menu.AddItem( "检查后保存路点", 4 );
			menu.AddItem( "直接保存路点", 5 );
			menu.AddItem( "重新载入路点", 6 );
			menu.AddItem( "检查路点", 7 );
			menu.AddItem( "穿墙开关", 8 );
			menu.AddItem( "上一页...", 9 );
			break;
		}

		case AgPB_MENU_WP_TOOLS:
		{
			menu.Reset( "路点编辑辅助", szContext );
			menu.AddItem( "传送到目标点", 1 );
			menu.AddItem( "连线显示:全部/仅最近", 2 );
			menu.AddItem( "配色说明(控制台)", 3 );
			menu.AddItem( "显示/隐藏路点序号", 4 );
			menu.AddItem( "更多路点类型...", 5 );
			menu.AddItem( "更多路点标志...", 6 );
			menu.SetCancel( "返回路点第 2 页", BackToWaypointPage2 );
			break;
		}

		case AgPB_MENU_WP_ADD:
		{
			menu.Reset( "添加路点", szContext );
			menu.AddItem( "普通点", 1 ); // Adding encodes flags + 1 so a normal point has an action.
			menu.AddItem( "匪方重要点", AgPB_WP_TERRORIST + 1 );
			menu.AddItem( "反恐方重要点", AgPB_WP_COUNTER + 1 );
			menu.AddItem( infection ? "回避点" : "梯子点", ( infection ? AgPB_WP_AVOID : AgPB_WP_LADDER ) + 1 );
			menu.AddItem( "人质救援点", AgPB_WP_RESCUE + 1 );
			menu.AddItem( "驻守点", AgPB_WP_CAMP + 1 );
			if ( infection )
				menu.SetItem( 7, "切换已有载具点的直升机标志", ToggleHelicopter );
			menu.SetItem( 8, "地图目标点", AgPB_WP_GOAL + 1 );
			menu.SetItem( 9, "跳跃点", AgPB_WP_JUMP + 1 );
			if ( infection )
				menu.SetCancel( "返回路点第 1 页", BackToWaypoints );
			break;
		}

		case AgPB_MENU_WP_ADD2:
		{
			menu.Reset( "更多路点类型", szContext );
			menu.AddItem( "等电梯", AgPB_WP_LIFT + 1 );
			menu.AddItem( "狙击点", AgPB_WP_SNIPER + 1 );
			menu.AddItem( "感染模式人类驻守点", AgPB_WP_ZMHMCAMP + 1 );
			menu.AddItem( "蹲行点", AgPB_WP_CROUCH + 1 );
			menu.AddItem( "需要按按钮", AgPB_WP_USEBUTTON + 1 );
			menu.AddItem( "检查地面支撑 (FALLCHECK)", AgPB_WP_FALLCHECK + 1 );
			menu.AddItem( "别侧移(防掉落)", AgPB_WP_FALLRISK + 1 );
			menu.AddItem( "回避点", AgPB_WP_AVOID + 1 );
			menu.AddItem( "梯子点", AgPB_WP_LADDER + 1 );
			menu.SetCancel( "返回编辑辅助", BackToWaypointTools );
			break;
		}

		case AgPB_MENU_WP_FLAGS1:
		{
			menu.Reset( infection ? "切换路点标志 (1/3)" : "切换路点标志", szContext );
			if ( infection )
				menu.SetItem( 1, "检查地面支撑 (FALLCHECK)", AgPB_WP_FALLCHECK );
			menu.SetItem( 2, "匪方专用", AgPB_WP_TERRORIST );
			menu.SetItem( 3, "反恐方专用", AgPB_WP_COUNTER );
			menu.SetItem( 4, "等电梯", AgPB_WP_LIFT );
			menu.SetItem( 5, infection ? "直升机载具" : "狙击点", infection ? AgPB_WP_HELICOPTER : AgPB_WP_SNIPER );
			menu.SetItem( 6, "感染模式人类驻守点", AgPB_WP_ZMHMCAMP );
			if ( infection )
			{
				menu.SetItem( 7, "清空可编辑标志", ClearWaypointFlags );
				menu.SetItem( 8, "上一页...", OpenFlagsPage3 );
				menu.SetItem( 9, "下一页...", OpenFlagsPage2 );
				menu.SetCancel( "返回路点第 1 页", BackToWaypoints );
			}
			else
			{
				menu.SetItem( 7, "蹲行点", AgPB_WP_CROUCH );
				menu.SetItem( 8, "驻守点", AgPB_WP_CAMP );
				menu.SetItem( 9, "清空可编辑标志", ClearWaypointFlags );
			}
			break;
		}

		case AgPB_MENU_WP_FLAGS2:
		{
			menu.Reset( "切换路点标志 (2/3)", szContext );
			menu.SetItem( 1, "需要按按钮", AgPB_WP_USEBUTTON );
			menu.SetItem( 6, "别侧移(防掉落)", AgPB_WP_FALLRISK );
			menu.SetItem( 8, "上一页...", OpenFlagsPage1 );
			menu.SetItem( 9, "下一页...", OpenFlagsPage3 );
			menu.SetCancel( "返回路点第 1 页", BackToWaypoints );
			break;
		}

		case AgPB_MENU_WP_FLAGS3:
		{
			menu.Reset( "切换路点标志 (3/3)", szContext );
			menu.SetItem( 1, "蹲行点", AgPB_WP_CROUCH );
			menu.SetItem( 4, "回避点", AgPB_WP_AVOID );
			menu.SetItem( 5, "跳跃点", AgPB_WP_JUMP );
			menu.SetItem( 8, "上一页...", OpenFlagsPage2 );
			menu.SetItem( 9, "下一页...", OpenFlagsPage1 );
			menu.SetCancel( "返回路点第 1 页", BackToWaypoints );
			break;
		}

		case AgPB_MENU_WP_EXTRA_FLAGS:
			menu.Reset( "更多路点标志", szContext );
			menu.AddItem( "梯子点", AgPB_WP_LADDER );
			if ( infection )
			{
				menu.AddItem( "驻守点", AgPB_WP_CAMP );
				menu.AddItem( "狙击点", AgPB_WP_SNIPER );
			}
			else
			{
				menu.AddItem( "检查地面支撑 (FALLCHECK)", AgPB_WP_FALLCHECK );
				menu.AddItem( "需要按按钮", AgPB_WP_USEBUTTON );
				menu.SetItem( 6, "跳跃点", AgPB_WP_JUMP );
				menu.AddItem( "回避点", AgPB_WP_AVOID );
				menu.AddItem( "别侧移(防掉落)", AgPB_WP_FALLRISK );
			}
			menu.SetItem( 4, "地图目标点", AgPB_WP_GOAL );
			menu.SetItem( 5, "人质救援点", AgPB_WP_RESCUE );
			menu.SetCancel( "返回编辑辅助", BackToWaypointTools );
			break;

		case AgPB_MENU_WP_RADIUS:
		{
			menu.Reset( "路点半径", szContext );
			menu.AddItem( "半径 0", 1 );
			menu.AddItem( "半径 8", 2 );
			menu.AddItem( "半径 16", 3 );
			menu.AddItem( "半径 32", 4 );
			menu.AddItem( "半径 48", 5 );
			menu.AddItem( "半径 64", 6 );
			menu.AddItem( "半径 80", 7 );
			menu.AddItem( "半径 96", 8 );
			menu.AddItem( "半径 128", 9 );
			break;
		}

		case AgPB_MENU_WP_PATH:
		{
			menu.Reset( "创建连线 (最近点 -> 目标点)", szContext );
			menu.AddItem( "单向:最近->目标", 1 );
			menu.AddItem( "单向:目标->最近", 2 );
			menu.AddItem( "双向", 3 );
			if ( infection )
			{
				menu.AddItem( "跳跃连线", 4 );
				menu.AddItem( "僵尸叠罗汉连线标记", 5 );
				menu.AddItem( "仅通视", 6 );
				menu.AddItem( "删除这条连线", 7 );
				menu.SetCancel( "返回路点第 1 页", BackToWaypoints );
			}
			else
			{
				menu.AddItem( "删除这条连线", 7 );
				menu.AddItem( "跳跃连线", 4 );
				menu.AddItem( "叠罗汉连线标记", 5 );
				menu.AddItem( "仅通视", 6 );
			}
			break;
		}

		default:
			return;
	}

	AgPB_MenuShow( pClient, iMenuId, menu );
}

void AgPB_MenuDispatch( edict_t *pClient, int iMenuId, int iChoice )
{
	switch ( iMenuId )
	{
		case AgPB_MENU_MAIN:
		{
			switch ( iChoice )
			{
				case 1: AgPB_OpenBotControlMenu( pClient ); break;
				case 2: AgPB_OpenMenu( pClient, AgPB_MENU_FEATURES ); break;
				case 3: AgPB_OpenBotFillMenu( pClient ); break;
				case 4: AgPB_EndRound( pClient ); break;
			}
			break;
		}

		case AgPB_MENU_FEATURES:
			switch ( iChoice )
			{
				case 1: AgPB_OpenMenu( pClient, AgPB_MENU_BOT_WEAPONS ); break;
				case 2: AgPB_OpenMenu( pClient, AgPB_MENU_WP_MAIN ); break;
				case 3: AgPB_OpenBotPersonalityMenu( pClient ); break;
				case 4:
					if ( AgPB_DrawAvailable() )
					{
						agpb_debug.SetValue( !agpb_debug.GetBool() );
						PrintTo( pClient, "debug mode %s\n", agpb_debug.GetBool() ? "enabled" : "disabled" );
					}
					else
						PrintTo( pClient, "debug overlay unavailable\n" );
					break;
				case 5:
				{
					IPlayerInfo *info = playerinfomanager->GetPlayerInfo( pClient );
					if ( info != NULL && !info->IsDead() && AgPB_IsPlayingTeam( info->GetTeamIndex() ) )
						AgPB_OpenMenu( pClient, AgPB_MENU_BOT_COMMANDS );
					else
						PrintTo( pClient, "bot commands require a live player\n" );
					break;
				}
			}
			break;

		case AgPB_MENU_BOT_WEAPONS:
			if ( AgPBWeaponSelect::SetWeaponMode( iChoice ) )
				PrintTo( pClient, "bot weapon mode %d selected\n", iChoice );
			break;

		case AgPB_MENU_BOT_COMMANDS:
			if ( !AgPB_RequestBotDrop( pClient, iChoice == 3 ) )
				PrintTo( pClient, "no teammate bot can drop the requested item\n" );
			break;

		case AgPB_MENU_WP_MAIN:
		{
			switch ( iChoice )
			{
				case 1: AgPB_EditToggleShow( pClient ); AgPB_OpenMenu( pClient, AgPB_MENU_WP_MAIN ); break;
				case 2: AgPB_EditCache( pClient ); AgPB_OpenMenu( pClient, AgPB_MENU_WP_MAIN ); break;
				case 3: AgPB_OpenMenu( pClient, AgPB_MENU_WP_PATH ); break;
				case 4: AgPB_EditCut( pClient ); AgPB_OpenMenu( pClient, AgPB_MENU_WP_MAIN ); break;
				case 5: AgPB_OpenMenu( pClient, AgPB_MENU_WP_ADD ); break;
				case 6: AgPB_EditDeleteNearest( pClient ); AgPB_OpenMenu( pClient, AgPB_MENU_WP_MAIN ); break;
				case 8: AgPB_OpenMenu( pClient, AgPB_MENU_WP_RADIUS ); break;
				case 9: AgPB_OpenMenu( pClient, AgPB_MENU_WP_PAGE2 ); break;
			}
			break;
		}

		case AgPB_MENU_WP_PAGE2:
		{
			switch ( iChoice )
			{
				case 1: AgPB_EditStats( pClient ); AgPB_OpenMenu( pClient, AgPB_MENU_WP_PAGE2 ); break;
				case 2: AgPB_OpenMenu( pClient, AgPB_MENU_WP_TOOLS ); break;
				case 3: AgPB_OpenMenu( pClient, AgPB_MENU_WP_FLAGS1 ); break;
				case 4: EditSaveWaypoints( pClient, true ); AgPB_OpenMenu( pClient, AgPB_MENU_WP_PAGE2 ); break;
				case 5: EditSaveWaypoints( pClient, false ); AgPB_OpenMenu( pClient, AgPB_MENU_WP_PAGE2 ); break;
				case 6: BotWaypoints().Load(); PrintTo( pClient, "waypoints loaded: %s\n", BotWaypoints().Status() ); AgPB_OpenMenu( pClient, AgPB_MENU_WP_PAGE2 ); break;
				case 7: AgPB_EditCheck( pClient ); AgPB_OpenMenu( pClient, AgPB_MENU_WP_PAGE2 ); break;
				case 8: AgPB_EditToggleNoclip( pClient ); AgPB_OpenMenu( pClient, AgPB_MENU_WP_PAGE2 ); break;
				case 9: AgPB_OpenMenu( pClient, AgPB_MENU_WP_MAIN ); break;
			}
			break;
		}

		case AgPB_MENU_WP_TOOLS:
		{
			switch ( iChoice )
			{
				case 1:
				{
					int iTarget = AgPB_EditTargetWaypoint();

					if ( !BotWaypoints().IsValid( iTarget ) )
						iTarget = BotWaypointEditor().iNearest;

					AgPB_EditTeleport( pClient, iTarget );
					AgPB_OpenMenu( pClient, AgPB_MENU_WP_TOOLS );
					break;
				}
				case 2: AgPB_EditToggleAllLinks( pClient ); AgPB_OpenMenu( pClient, AgPB_MENU_WP_TOOLS ); break;
				case 3: AgPB_DrawPrintLegend( pClient ); AgPB_OpenMenu( pClient, AgPB_MENU_WP_TOOLS ); break;
				case 4: AgPB_EditToggleLabels( pClient ); AgPB_OpenMenu( pClient, AgPB_MENU_WP_TOOLS ); break;
				case 5: AgPB_OpenMenu( pClient, AgPB_MENU_WP_ADD2 ); break;
				case 6: AgPB_OpenMenu( pClient, AgPB_MENU_WP_EXTRA_FLAGS ); break;
				case BackToWaypointPage2: AgPB_OpenMenu( pClient, AgPB_MENU_WP_PAGE2 ); break;
			}
			break;
		}

		case AgPB_MENU_WP_ADD:
		case AgPB_MENU_WP_ADD2:
		{
			switch ( iChoice )
			{
				case BackToWaypoints: AgPB_OpenMenu( pClient, AgPB_MENU_WP_MAIN ); break;
				case BackToWaypointTools: AgPB_OpenMenu( pClient, AgPB_MENU_WP_TOOLS ); break;
				case ToggleHelicopter:
					AgPB_EditToggleFlag( pClient, AgPB_WP_HELICOPTER, "HELICOPTER" );
					AgPB_OpenMenu( pClient, iMenuId );
					break;
				default:
				{
					const unsigned int flags = iChoice - 1;
					char flagName[32];
					AgPB_WaypointFlagsString( flags, flagName, sizeof( flagName ) );
					AgPB_EditAddType( pClient, flags, flags != 0 ? flagName : "normal" );
					AgPB_OpenMenu( pClient, iMenuId );
					break;
				}
			}
			break;
		}

		case AgPB_MENU_WP_FLAGS1:
		case AgPB_MENU_WP_FLAGS2:
		case AgPB_MENU_WP_FLAGS3:
		case AgPB_MENU_WP_EXTRA_FLAGS:
		{
			switch ( iChoice )
			{
				case BackToWaypoints: AgPB_OpenMenu( pClient, AgPB_MENU_WP_MAIN ); break;
				case BackToWaypointTools: AgPB_OpenMenu( pClient, AgPB_MENU_WP_TOOLS ); break;
				case OpenFlagsPage1: AgPB_OpenMenu( pClient, AgPB_MENU_WP_FLAGS1 ); break;
				case OpenFlagsPage2: AgPB_OpenMenu( pClient, AgPB_MENU_WP_FLAGS2 ); break;
				case OpenFlagsPage3: AgPB_OpenMenu( pClient, AgPB_MENU_WP_FLAGS3 ); break;
				case ClearWaypointFlags: AgPB_EditClearFlags( pClient ); AgPB_OpenMenu( pClient, iMenuId ); break;
				default:
				{
					char flagName[32];
					AgPB_WaypointFlagsString( iChoice, flagName, sizeof( flagName ) );
					AgPB_EditToggleFlag( pClient, iChoice, flagName );
					AgPB_OpenMenu( pClient, iMenuId );
					break;
				}
			}
			break;
		}

		case AgPB_MENU_WP_RADIUS:
		{
			static const int s_Radius[] = { 0, 8, 16, 32, 48, 64, 80, 96, 128 };

			if ( iChoice >= 1 && iChoice <= 9 )
			{
				AgPB_EditSetRadius( pClient, s_Radius[iChoice - 1] );
				AgPB_OpenMenu( pClient, AgPB_MENU_WP_RADIUS );
			}
			break;
		}

		case AgPB_MENU_WP_PATH:
		{
			switch ( iChoice )
			{
				case 1: AgPB_EditConnect( pClient, 0 ); AgPB_OpenMenu( pClient, AgPB_MENU_WP_PATH ); break;
				case 2: AgPB_EditConnect( pClient, 1 ); AgPB_OpenMenu( pClient, AgPB_MENU_WP_PATH ); break;
				case 3: AgPB_EditConnect( pClient, 2 ); AgPB_OpenMenu( pClient, AgPB_MENU_WP_PATH ); break;
				case 4: AgPB_EditConnect( pClient, 3 ); AgPB_OpenMenu( pClient, AgPB_MENU_WP_PATH ); break;
				case 5: AgPB_EditConnect( pClient, 4 ); AgPB_OpenMenu( pClient, AgPB_MENU_WP_PATH ); break;
				case 6: AgPB_EditConnect( pClient, 5 ); AgPB_OpenMenu( pClient, AgPB_MENU_WP_PATH ); break;
				case 7: AgPB_EditCut( pClient ); AgPB_OpenMenu( pClient, AgPB_MENU_WP_PATH ); break;
				case BackToWaypoints: AgPB_OpenMenu( pClient, AgPB_MENU_WP_MAIN ); break;
			}
			break;
		}

		default:
			AgPB_BotMenuDispatch( pClient, iMenuId, iChoice );
			break;
	}
}

// ---------------------------------------------------------------------------
// 控制台命令
// ---------------------------------------------------------------------------

void AgPB_Cmd_Menu( const CCommand &args )
{
	edict_t *pHost = AgPB_MenuCommandHost();

	if ( pHost == NULL )
	{
		if ( engine != NULL && engine->IsDedicatedServer() )
			META_CONPRINTF( "[AgPB] the menu is available to the listen host\n" );
		return;
	}

	if ( args.ArgC() >= 2 && AgPB_MenuSelect( pHost, V_atoi( args.Arg( 1 ) ) ) )
		return;

	AgPB_OpenMenu( pHost, AgPB_MENU_MAIN );
}

void AgPB_Cmd_Show( const CCommand &args )
{
	edict_t *pHost = AgPB_FindHost();

	if ( args.ArgC() >= 2 )
	{
		const bool bOn = ( V_atoi( args.Arg( 1 ) ) != 0 );

		agpb_wp_show.SetValue( bOn ? 1 : 0 );
		BotWaypointEditor().bShow = bOn;

		PrintTo( pHost, "waypoint drawing %s\n", bOn ? "ON" : "OFF" );
		return;
	}

	AgPB_EditToggleShow( pHost );
}

void AgPB_Cmd_Labels( const CCommand &args )
{
	edict_t *pHost = AgPB_FindHost();

	if ( args.ArgC() >= 2 )
	{
		const bool bOn = ( V_atoi( args.Arg( 1 ) ) != 0 );

		agpb_wp_labels.SetValue( bOn ? 1 : 0 );
		BotWaypointEditor().bLabels = bOn;

		PrintTo( pHost, "waypoint index labels %s\n", bOn ? "ON" : "OFF" );
		return;
	}

	AgPB_EditToggleLabels( pHost );
}

void AgPB_Cmd_AllLinks( const CCommand &args )
{
	edict_t *pHost = AgPB_FindHost();
	AgPBWaypointEditor &ed = BotWaypointEditor();

	const bool bOn = ( args.ArgC() >= 2 ) ? ( V_atoi( args.Arg( 1 ) ) != 0 ) : !ed.bAllLinks;

	agpb_wp_alllinks.SetValue( bOn ? 1 : 0 );
	ed.bAllLinks = bOn;

	PrintTo( pHost, "drawing %s links\n", bOn ? "ALL" : "nearest-only" );
}

void AgPB_Cmd_Cache( const CCommand &args )
{
	AgPB_EditCache( AgPB_FindHost() );
}

void AgPB_Cmd_Type( const CCommand &args )
{
	edict_t *pHost = AgPB_FindHost();

	if ( args.ArgC() < 2 )
	{
		PrintTo( pHost, "usage: agpb_wp_type <normal|t|ct|avoid|rescue|camp|zmhmcamp|goal|jump|"
		                "crouch|ladder|usebutton|sniper|lift|fallcheck|fallrisk>\n" );
		return;
	}

	const char *pszName = args.Arg( 1 );
	const unsigned int uFlags = AgPB_WaypointFlagByName( pszName );

	if ( uFlags == 0 && V_stricmp( pszName, "normal" ) != 0 )
	{
		PrintTo( pHost, "unknown waypoint type '%s'\n", pszName );
		return;
	}

	AgPB_EditAddType( pHost, uFlags, pszName );
}

void AgPB_Cmd_Flag( const CCommand &args )
{
	edict_t *pHost = AgPB_FindHost();

	if ( args.ArgC() < 2 )
	{
		PrintTo( pHost, "usage: agpb_wp_flag <flag|clear>  (camp zmhmcamp goal rescue avoid usebutton "
		                "ladder crouch jump lift fallcheck fallrisk sniper t ct helicopter)\n"
		                "fallcheck checks ground support along adjacent walking links\n"
		                "helicopter requires an existing TRANSPORT binding\n" );
		return;
	}

	if ( V_stricmp( args.Arg( 1 ), "clear" ) == 0 )
	{
		AgPB_EditClearFlags( pHost );
		return;
	}

	const unsigned int uFlag = AgPB_WaypointFlagByName( args.Arg( 1 ) );

	if ( uFlag == 0 )
	{
		PrintTo( pHost, "unknown flag '%s'\n", args.Arg( 1 ) );
		return;
	}

	AgPB_EditToggleFlag( pHost, uFlag, args.Arg( 1 ) );
}

void AgPB_Cmd_JumpVelocity( const CCommand &args )
{
	edict_t *host = AgPB_FindHost();
	AgPB_RefreshHost();
	int from = BotWaypointEditor().iNearest, to = AgPB_EditTargetWaypoint();
	const bool explicitEdge = args.ArgC() == 3 || args.ArgC() == 6;
	const bool set = args.ArgC() == 4 || args.ArgC() == 6;
	if ( args.ArgC() != 1 && !explicitEdge && !set )
	{ PrintTo( host, "usage: agpb_wp_jumpvel [from to] [x y z] (nearest -> aimed target by default)\n" ); return; }
	if ( explicitEdge )
	{
		char *end = NULL;
		const long parsedFrom = strtol( args.Arg( 1 ), &end, 10 );
		if ( end == args.Arg( 1 ) || *end != '\0' || parsedFrom < 0 || parsedFrom >= AgPB_WP_MAX )
		{ PrintTo( host, "invalid source waypoint\n" ); return; }
		from = (int)parsedFrom;
		const long parsedTo = strtol( args.Arg( 2 ), &end, 10 );
		if ( end == args.Arg( 2 ) || *end != '\0' || parsedTo < 0 || parsedTo >= AgPB_WP_MAX )
		{ PrintTo( host, "invalid target waypoint\n" ); return; }
		to = (int)parsedTo;
	}
	unsigned int flags = 0;
	CAgPBWaypoints &wp = BotWaypoints();
	if ( !wp.IsConnected( from, to, &flags ) || ( flags & AgPB_PATH_JUMP ) == 0 )
	{ PrintTo( host, "select an existing directed jump link; no links or flags were changed\n" ); return; }
	if ( set )
	{
		Vector velocity;
		for ( int axis = 0; axis < 3; ++axis )
		{
			const char *text = args.Arg( ( explicitEdge ? 3 : 1 ) + axis );
			char *end = NULL;
			velocity[axis] = strtof( text, &end );
			if ( end == text || *end != '\0' || !IsFinite( velocity[axis] ) || fabsf( velocity[axis] ) > 2000.0f )
			{ PrintTo( host, "jump velocity components must be finite and within -2000..2000\n" ); return; }
		}
		if ( !wp.SetJumpVelocity( from, to, velocity ) )
		{ PrintTo( host, "jump velocity update rejected\n" ); return; }
	}
	const Vector velocity = wp.JumpVelocity( from, to );
	PrintTo( host, "jump velocity #%d -> #%d = (%.6f,%.6f,%.6f), pre-jump world units/s%s\n",
		from, to, velocity.x, velocity.y, velocity.z, set ? "; save explicitly with agpb_wp_save" : "" );
}

void AgPB_Cmd_Radius( const CCommand &args )
{
	if ( args.ArgC() < 2 )
	{
		PrintTo( AgPB_FindHost(), "usage: agpb_wp_radius <0..255>\n" );
		return;
	}

	AgPB_EditSetRadius( AgPB_FindHost(), V_atoi( args.Arg( 1 ) ) );
}

void AgPB_Cmd_Connect( const CCommand &args )
{
	int iMode = 2;

	if ( args.ArgC() >= 2 )
	{
		const char *pszMode = args.Arg( 1 );

		if ( V_stricmp( pszMode, "out" ) == 0 )
			iMode = 0;
		else if ( V_stricmp( pszMode, "in" ) == 0 )
			iMode = 1;
		else if ( V_stricmp( pszMode, "both" ) == 0 )
			iMode = 2;
		else if ( V_stricmp( pszMode, "jump" ) == 0 )
			iMode = 3;
		else if ( V_stricmp( pszMode, "boost" ) == 0 )
			iMode = 4;
		else if ( V_stricmp( pszMode, "visible" ) == 0 )
			iMode = 5;
		else
		{
			PrintTo( AgPB_FindHost(), "usage: agpb_wp_connect <out|in|both|jump|boost|visible>\n" );
			return;
		}
	}

	AgPB_EditConnect( AgPB_FindHost(), iMode );
}

void AgPB_Cmd_Cut( const CCommand &args )
{
	AgPB_EditCut( AgPB_FindHost() );
}

void AgPB_Cmd_Teleport( const CCommand &args )
{
	edict_t *pHost = AgPB_FindHost();

	int iIndex = -1;

	if ( args.ArgC() >= 2 )
		iIndex = V_atoi( args.Arg( 1 ) );
	else
	{
		AgPB_RefreshHost();
		iIndex = AgPB_EditTargetWaypoint();
	}

	AgPB_EditTeleport( pHost, iIndex );
}

void AgPB_Cmd_Noclip( const CCommand &args )
{
	AgPB_EditToggleNoclip( AgPB_FindHost() );
}

void AgPB_Cmd_Check( const CCommand &args )
{
	AgPB_EditCheck( AgPB_FindHost() );
}

void AgPB_Cmd_Stats( const CCommand &args )
{
	AgPB_EditStats( AgPB_FindHost() );
}

void AgPB_Cmd_Legend( const CCommand &args )
{
	edict_t *pHost = AgPB_FindHost();

	if ( pHost != NULL )
		AgPB_DrawPrintLegend( pHost );
}

/** agpb_wp_reach [idx] —— 报告"你站这儿能不能走到那个点、要不要跳"。 */
void AgPB_Cmd_Reach( const CCommand &args )
{
	CAgPBWaypoints &wp = BotWaypoints();
	edict_t *pHost = AgPB_FindHost();

	if ( pHost == NULL )
	{
		META_CONPRINTF( "[AgPB] no human player\n" );
		return;
	}

	AgPB_RefreshHost();

	AgPBWaypointEditor &ed = BotWaypointEditor();

	int iIndex = ( args.ArgC() >= 2 ) ? V_atoi( args.Arg( 1 ) ) : AgPB_EditTargetWaypoint();

	if ( !ed.bHostValid )
	{
		PrintTo( pHost, "no human player position\n" );
		return;
	}

	if ( !wp.IsValid( iIndex ) )
	{
		PrintTo( pHost, "usage: agpb_wp_reach [idx] (aim at a waypoint, or cache one first)\n" );
		return;
	}

	const Vector &vTarget = ed.displayOrigins[iIndex];
	if ( !vTarget.IsValid() )
	{
		PrintTo( pHost, "waypoint #%d unavailable (missing transport or position)\n", iIndex );
		return;
	}
	const Vector vFrom = ed.vHostOrigin;

	const bool bReach = wp.Reachable( vFrom, vTarget, pHost );
	const bool bJump = wp.MustJump( vFrom, vTarget, pHost );

	PrintTo( pHost, "-> #%d: dist %.0f, reachable=%s, must-jump=%s\n",
	         iIndex, ( vTarget - vFrom ).Length(),
	         bReach ? "YES" : "NO", bJump ? "YES" : "NO" );

	// 打点时最关心的是"我脚下这个点 -> 目标点"这条边
	const int iNearest = ed.iNearest;

	if ( wp.IsValid( iNearest ) && iNearest != iIndex )
	{
		unsigned int uFlags = 0;
		const bool bEdge = wp.IsConnected( iNearest, iIndex, &uFlags );
		const bool bEdgeJump = wp.MustJump( ed.displayOrigins[iNearest], vTarget, pHost );

		PrintTo( pHost, "   edge #%d -> #%d: %s, must-jump=%s, flags=0x%X\n",
		         iNearest, iIndex, bEdge ? "exists" : "missing",
		         bEdgeJump ? "YES" : "NO", uFlags );
	}
}

