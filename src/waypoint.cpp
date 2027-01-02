/**
 * AgPB - 路点系统实现。数据模型移植自 EBot 的 Waypoint 类
 * （refs/CS-EBOT/include/core.h:502 struct Path / source/waypoint.cpp）。
 *
 * 存盘走 tier1：CUtlBuffer 逐字段 Put / Get + IFileSystem::WriteFile。
 * 不直接落结构体 —— 以后改结构不会把老文件全读坏。
 *
 * 连接是双向的（EBot 的编辑器也是成对 AddPath）。
 */

#include <tier1/utlbuffer.h>
#include <tier1/strtools.h>
#include <filesystem.h>
#include <trace.h>
#include <engine/IEngineTrace.h>
#include <ihandleentity.h>
#include <iserverunknown.h>
#include <mathlib/mathlib.h>

#include "bot.h"
#include "obstacle.h"
#include "transport.h"
#include "waypoint.h"
#include "ze_escape_plan.h"

extern IVEngineServer *engine;
extern IEngineTrace *enginetrace;
extern IServerGameEnts *gameents;
extern ICvar *icvar;
extern CGlobalVars *gpGlobals;

// wpedit.cpp 里定义（EBot 的 ebot_analyze_max_jump_height，默认 62）
extern ConVar agpb_wp_maxjump;
extern ConVar agpb_wp_hullmode;

// wpedit.cpp 里实现：listen server 的"房主"（第一个非假客户端玩家）
edict_t *AgPB_FindHost();

// 插件链接不到 game DLL 里的 filesystem 全局，由 plugin.cpp 在 Load 时注入。
static IFileSystem *s_pFileSystem = NULL;

void CAgPBWaypoints::SetFileSystem( IFileSystem *pFileSystem )
{
	s_pFileSystem = pFileSystem;
}

// 已经为哪张图尝试过读盘 —— 读不到（新图还没打点）是正常情况，
// 不能每帧都去碰磁盘。
static char s_szLoadAttempted[64] = { 0 };

CAgPBWaypoints &BotWaypoints()
{
	static CAgPBWaypoints s_Waypoints;
	return s_Waypoints;
}

static const char *AgPB_WaypointAuthor = "AgPB";

// ---------------------------------------------------------------------------
// 基础
// ---------------------------------------------------------------------------

void CAgPBWaypoints::SetStatus( const char *pszText )
{
	Q_strncpy( m_szStatus, ( pszText != NULL ) ? pszText : "", sizeof( m_szStatus ) );
}

void CAgPBWaypoints::RebuildFile()
{
	if ( m_szMapName[0] == '\0' )
	{
		m_szFile[0] = '\0';
		return;
	}

	Q_snprintf( m_szFile, sizeof( m_szFile ), "addons/AgPB/waypoints/%s.agpw", m_szMapName );
}

void CAgPBWaypoints::Clear()
{
	++m_Revision;
	m_GroundSupport.RemoveAll();
	m_Paths.RemoveAll();
	m_iTransportCount = 0;
	m_FileVersion = 1;
	m_szMapName[0] = '\0';
	m_szFile[0] = '\0';
	m_szStatus[0] = '\0';
}

bool CAgPBWaypoints::SetMapName( const char *pszMapName )
{
	if ( pszMapName == NULL || pszMapName[0] == '\0' )
		return false;

	// 同一张图只处理一次（plugin 每帧都会调它）
	if ( V_strcmp( s_szLoadAttempted, pszMapName ) == 0 )
		return ( m_Paths.Count() > 0 );

	++m_Revision;
	m_GroundSupport.RemoveAll();
	m_Paths.RemoveAll();
	m_iTransportCount = 0;
	m_FileVersion = 1;

	Q_strncpy( m_szMapName, pszMapName, sizeof( m_szMapName ) );
	Q_strncpy( s_szLoadAttempted, pszMapName, sizeof( s_szLoadAttempted ) );

	RebuildFile();
	AgPB_LoadRouteIO( engine );

	return Load();
}

const AgPBPath *CAgPBWaypoints::Get( int i ) const
{
	return IsValid( i ) ? &m_Paths[i] : NULL;
}

const AgPBTransport *CAgPBWaypoints::GetTransport( int index ) const
{
	const AgPBPath *point = Get( index );
	return point != NULL && ( point->flags & AgPB_WP_TRANSPORT ) != 0 &&
		point->transport.targetname[0] != '\0' ? &point->transport : NULL;
}

AgPBPath *CAgPBWaypoints::GetMutable( int i )
{
	++m_Revision;
	m_GroundSupport.RemoveAll();
	return IsValid( i ) ? &m_Paths[i] : NULL;
}

// ---------------------------------------------------------------------------
// 增删查
// ---------------------------------------------------------------------------

int CAgPBWaypoints::Add( const Vector &vOrigin, unsigned int flags )
{
	if ( ( flags & ( AgPB_WP_TRANSPORT | AgPB_WP_HELICOPTER ) ) != 0 )
	{
		SetStatus( "create transport nodes with an explicit waypoint plan" );
		return -1;
	}
	if ( m_Paths.Count() >= AgPB_WP_MAX )
	{
		SetStatus( "waypoint limit reached" );
		return -1;
	}

	AgPBPath path;
	path.origin = vOrigin;
	path.flags = flags;
	path.radius = 0;
	path.mesh = 0;
	path.gravity = 0.0f;
	V_memset( path.transport.targetname, 0, sizeof( path.transport.targetname ) );
	path.transport.localAnchor.Init();
	path.transport.arrivalOrigin.Init();

	for ( int s = 0; s < AgPB_WP_MAX_PATH_INDEX; ++s )
	{
		path.index[s] = -1;
		path.connectionFlags[s] = 0;
		path.connectionVelocity[s].Init();
	}

	++m_Revision;
	m_Paths.AddToTail( path );

	return m_Paths.Count() - 1;
}

void CAgPBWaypoints::Delete( int i )
{
	if ( !IsValid( i ) )
		return;

	if ( GetTransport( i ) != NULL ) --m_iTransportCount;
	++m_Revision;
	m_Paths.Remove( i );
	m_GroundSupport.RemoveAll();

	// 修所有还在的连边：指向 i 的清掉，大于 i 的整体减一
	for ( int p = 0; p < m_Paths.Count(); ++p )
	{
		AgPBPath &path = m_Paths[p];

		for ( int s = 0; s < AgPB_WP_MAX_PATH_INDEX; ++s )
		{
			if ( path.index[s] < 0 )
				continue;

			if ( path.index[s] == i )
			{
				path.index[s] = -1;
				path.connectionFlags[s] = 0;
				path.connectionVelocity[s].Init();
			}
			else if ( path.index[s] > i )
			{
				path.index[s] = (short)( path.index[s] - 1 );
			}
		}
	}
}

int CAgPBWaypoints::FindNearest( const Vector &vOrigin, float flMaxDist ) const
{
	const float flMaxSqr = flMaxDist * flMaxDist;

	int   iBest = -1;
	float flBestSqr = 0.0f;

	for ( int i = 0; i < m_Paths.Count(); ++i )
	{
		const float flSqr = ( m_Paths[i].origin - vOrigin ).LengthSqr();

		if ( flSqr > flMaxSqr )
			continue;

		if ( iBest < 0 || flSqr < flBestSqr )
		{
			iBest = i;
			flBestSqr = flSqr;
		}
	}

	return iBest;
}

int CAgPBWaypoints::FindFarthest( const Vector &vOrigin, float flMinDist ) const
{
	const float flMinSqr = flMinDist * flMinDist;

	int   iBest = -1;
	float flBestSqr = 0.0f;

	for ( int i = 0; i < m_Paths.Count(); ++i )
	{
		const float flSqr = ( m_Paths[i].origin - vOrigin ).LengthSqr();

		if ( flSqr < flMinSqr )
			continue;

		if ( iBest < 0 || flSqr > flBestSqr )
		{
			iBest = i;
			flBestSqr = flSqr;
		}
	}

	return iBest;
}

// ---------------------------------------------------------------------------
// 连边
// ---------------------------------------------------------------------------

/** 返回 path 里指向 iTarget 的槽位下标；没有返回 -1。 */
static int FindLinkSlot( const AgPBPath &path, int iTarget )
{
	for ( int s = 0; s < AgPB_WP_MAX_PATH_INDEX; ++s )
	{
		if ( path.index[s] == iTarget )
			return s;
	}

	return -1;
}

/** 返回第一个空槽；满了返回 -1。 */
static int FindFreeSlot( const AgPBPath &path )
{
	for ( int s = 0; s < AgPB_WP_MAX_PATH_INDEX; ++s )
	{
		if ( path.index[s] < 0 )
			return s;
	}

	return -1;
}

static bool ValidJumpVelocity( const Vector &velocity )
{
	return velocity.IsValid() && fabsf( velocity.x ) <= 2000.0f &&
		fabsf( velocity.y ) <= 2000.0f && fabsf( velocity.z ) <= 2000.0f;
}

bool CAgPBWaypoints::SetJumpVelocity( int from, int to, const Vector &velocity )
{
	if ( !IsValid( from ) || !IsValid( to ) || !ValidJumpVelocity( velocity ) ) return false;
	AgPBPath &path = m_Paths[from];
	const int slot = FindLinkSlot( path, to );
	if ( slot < 0 || ( path.connectionFlags[slot] & AgPB_PATH_JUMP ) == 0 ) return false;
	path.connectionVelocity[slot] = velocity;
	return true;
}

Vector CAgPBWaypoints::JumpVelocity( int from, int to ) const
{
	const AgPBPath *path = Get( from );
	if ( path == NULL ) return Vector( 0, 0, 0 );
	const int slot = FindLinkSlot( *path, to );
	return slot >= 0 && ( path->connectionFlags[slot] & AgPB_PATH_JUMP ) != 0
		? path->connectionVelocity[slot] : Vector( 0, 0, 0 );
}

bool CAgPBWaypoints::AddLink( int iFrom, int iTo, unsigned int flags )
{
	++m_Revision;
	if ( !IsValid( iFrom ) || !IsValid( iTo ) || iFrom == iTo )
		return false;

	AgPBPath &a = m_Paths[iFrom];
	AgPBPath &b = m_Paths[iTo];

	// 已经连过 → 当成"更新标志"，不算新增
	const int iExisting = FindLinkSlot( a, iTo );

	if ( iExisting >= 0 )
	{
		a.connectionFlags[iExisting] = (unsigned short)flags;
		if ( ( flags & AgPB_PATH_JUMP ) == 0 ) a.connectionVelocity[iExisting].Init();

		const int iBack = FindLinkSlot( b, iFrom );

		if ( iBack >= 0 )
		{
			b.connectionFlags[iBack] = (unsigned short)flags;
			if ( ( flags & AgPB_PATH_JUMP ) == 0 ) b.connectionVelocity[iBack].Init();
		}

		return false;
	}

	const int iSlotA = FindFreeSlot( a );
	const int iSlotB = FindFreeSlot( b );

	if ( iSlotA < 0 || iSlotB < 0 )
	{
		SetStatus( "no free link slot (8 max per waypoint)" );
		return false;
	}

	a.index[iSlotA] = (short)iTo;
	a.connectionFlags[iSlotA] = (unsigned short)flags;
	a.connectionVelocity[iSlotA].Init();

	b.index[iSlotB] = (short)iFrom;
	b.connectionFlags[iSlotB] = (unsigned short)flags;
	b.connectionVelocity[iSlotB].Init();

	return true;
}

bool CAgPBWaypoints::AddLinkDirected( int iFrom, int iTo, unsigned int flags )
{
	++m_Revision;
	if ( !IsValid( iFrom ) || !IsValid( iTo ) || iFrom == iTo )
		return false;

	AgPBPath &a = m_Paths[iFrom];

	// 已经连过 → 只更新标志（和 AddLink 一致）
	const int iExisting = FindLinkSlot( a, iTo );

	if ( iExisting >= 0 )
	{
		a.connectionFlags[iExisting] = (unsigned short)flags;
		if ( ( flags & AgPB_PATH_JUMP ) == 0 ) a.connectionVelocity[iExisting].Init();
		return false;
	}

	const int iSlot = FindFreeSlot( a );

	if ( iSlot < 0 )
	{
		SetStatus( "no free link slot (8 max per waypoint)" );
		return false;
	}

	a.index[iSlot] = (short)iTo;
	a.connectionFlags[iSlot] = (unsigned short)flags;
	a.connectionVelocity[iSlot].Init();

	return true;
}

bool CAgPBWaypoints::RemoveLink( int iFrom, int iTo )
{
	++m_Revision;
	if ( !IsValid( iFrom ) || !IsValid( iTo ) )
		return false;

	bool bAny = false;

	const int iSlotA = FindLinkSlot( m_Paths[iFrom], iTo );

	if ( iSlotA >= 0 )
	{
		m_Paths[iFrom].index[iSlotA] = -1;
		m_Paths[iFrom].connectionFlags[iSlotA] = 0;
		m_Paths[iFrom].connectionVelocity[iSlotA].Init();
		bAny = true;
	}

	const int iSlotB = FindLinkSlot( m_Paths[iTo], iFrom );

	if ( iSlotB >= 0 )
	{
		m_Paths[iTo].index[iSlotB] = -1;
		m_Paths[iTo].connectionFlags[iSlotB] = 0;
		m_Paths[iTo].connectionVelocity[iSlotB].Init();
		bAny = true;
	}

	return bAny;
}

bool CAgPBWaypoints::IsConnected( int iFrom, int iTo, unsigned int *pFlags ) const
{
	if ( !IsValid( iFrom ) || !IsValid( iTo ) )
		return false;

	const int iSlot = FindLinkSlot( m_Paths[iFrom], iTo );

	if ( iSlot < 0 )
		return false;

	if ( pFlags != NULL )
		*pFlags = m_Paths[iFrom].connectionFlags[iSlot];

	return true;
}

int CAgPBWaypoints::LinkCount() const
{
	int nTotal = 0;

	for ( int i = 0; i < m_Paths.Count(); ++i )
	{
		for ( int s = 0; s < AgPB_WP_MAX_PATH_INDEX; ++s )
		{
			const int iTo = m_Paths[i].index[s];

			if ( iTo < 0 )
				continue;

			// 只数一次：i -> iTo 且 iTo > i，或者 iTo 没有回边（单向）
			if ( iTo > i || !IsConnected( iTo, i ) )
				++nTotal;
		}
	}

	return nTotal;
}

// ---------------------------------------------------------------------------
// 寻路（移植 EBot source/navigate.cpp）
// ---------------------------------------------------------------------------
//
// EBot 那一套在 GoldSrc 上是异步的：界面线程 RequestPath -> 工作线程跑
// RunAsyncAStar -> 主线程 IsPathReady 取结果。MSM 插件里我们就在 GameFrame
// 里同步跑（点数量级只有几百，一次 A* 是微秒级），省掉线程和锁。

/**
 * 二叉最小堆，照抄 EBot navigate.cpp:1462 LocalPriorityQueue
 * （navigate.cpp:1127 PriorityQueue::RemoveLowest 是同一份代码）。
 *
 * 注意它的比较用的是 `<` 而不是 `<=`：优先级相等时也会继续下沉。
 * 不影响正确性，照抄即可。
 */
class CAgPBWaypointHeap
{
public:
	bool Setup( int nCapacity )
	{
		if ( nCapacity < 1 )
			return false;

		m_Nodes.SetSize( nCapacity );
		m_nSize = 0;
		return true;
	}

	bool IsEmpty() const { return ( m_nSize < 1 ); }

	void Insert( int iId, float flPriority )
	{
		if ( m_nSize >= m_Nodes.Count() )
			return;

		m_Nodes[m_nSize].id = (short)iId;
		m_Nodes[m_nSize].priority = flPriority;

		int iChild = m_nSize++;

		while ( iChild > 0 )
		{
			const int iParent = ( iChild - 1 ) / 2;

			if ( m_Nodes[iParent].priority < m_Nodes[iChild].priority )
				break;

			Swap( iParent, iChild );
			iChild = iParent;
		}
	}

	int RemoveLowest()
	{
		const int iResult = m_Nodes[0].id;

		--m_nSize;
		m_Nodes[0] = m_Nodes[m_nSize];

		int iParent = 0;
		int iChild = 1;

		const AgPBHeapNode ref = m_Nodes[0];

		while ( iChild < m_nSize )
		{
			const int iRight = iChild + 1;

			if ( iRight < m_nSize && m_Nodes[iRight].priority < m_Nodes[iChild].priority )
				iChild = iRight;

			if ( ref.priority < m_Nodes[iChild].priority )
				break;

			m_Nodes[iParent] = m_Nodes[iChild];
			iParent = iChild;
			iChild = ( 2 * iParent ) + 1;
		}

		m_Nodes[iParent] = ref;

		return iResult;
	}

private:
	struct AgPBHeapNode
	{
		short id;
		float priority;
	};

	void Swap( int a, int b )
	{
		const AgPBHeapNode tmp = m_Nodes[a];
		m_Nodes[a] = m_Nodes[b];
		m_Nodes[b] = tmp;
	}

	CUtlVector< AgPBHeapNode > m_Nodes;
	int m_nSize;
};

/**
 * 这个路点能不能走。
 * 对应 EBot GF_CostNormal（navigate.cpp:1233）开头那几个 65355.0f —— 那边是
 * "代价大到不可能被选中"，我们直接当不通。
 *
 *   AVOID      避开点
 *   DJUMP      需要队友叠罗汉（EBot 里只有僵尸用，我们没有配合逻辑）
 *   TERRORIST  阵营专用（EBot 是在选目标点时过滤的，这里一起做掉）
 *   COUNTER    同上；iTeam == 0 表示不过滤
 */
bool CAgPBWaypoints::IsWaypointPassable( int i, int iTeam ) const
{
	const unsigned int flags = m_Paths[i].flags;

	if ( flags & AgPB_WP_AVOID )
		return false;

	if ( flags & AgPB_WP_DJUMP )
		return false;

	if ( ( flags & AgPB_WP_TRANSPORT ) != 0 && GetTransport( i ) == NULL )
		return false;

	if ( ( flags & AgPB_WP_TERRORIST ) != 0 && iTeam != 0 && iTeam != AgPB_TEAM_T )
		return false;

	if ( ( flags & AgPB_WP_COUNTER ) != 0 && iTeam != 0 && iTeam != AgPB_TEAM_CT )
		return false;

	return true;
}

bool CAgPBWaypoints::IsPassable( int i, int iTeam ) const
{
	if ( !IsValid( i ) )
		return false;

	return IsWaypointPassable( i, iTeam );
}

bool CAgPBWaypoints::RequiresGroundSupport( int from, int to, unsigned int flags ) const
{
	const AgPBPath *start = Get( from );
	const AgPBPath *end = Get( to );
	if ( start == NULL || end == NULL || ( flags & AgPB_PATH_DOUBLE ) != 0 )
		return false;
	const unsigned int points = start->flags | end->flags;
	if ( ( points & AgPB_WP_TRANSPORT ) != 0 )
		return false; // 运行时按船舱锚点和真实载具判定支撑。
	return ( points & AgPB_WP_FALLCHECK ) != 0 &&
		( ( flags & AgPB_PATH_JUMP ) != 0 || ( points & ( AgPB_WP_LADDER | AgPB_WP_LIFT ) ) == 0 );
}

static bool ProbeWaypointSupport( const Vector &from, const Vector &to )
{
	BotEngineContext ctx;
	ctx.pEngine = engine;
	ctx.pTrace = enginetrace;
	ctx.pGameEnts = gameents;
	return AgPB_HasGroundSupport( ctx, from, to );
}

bool CAgPBWaypoints::PointHasGroundSupport( int waypoint ) const
{
	const AgPBPath *point = Get( waypoint );
	return point != NULL && ProbeWaypointSupport( point->origin, point->origin );
}

bool CAgPBWaypoints::LinkHasGroundSupport( int from, int to, unsigned int flags, bool jumpAirborne ) const
{
	if ( !RequiresGroundSupport( from, to, flags ) ) return true;
	if ( ( flags & AgPB_PATH_JUMP ) != 0 )
	{
		// A gap in the jump arc is expected. Test only authored anchors,
		// and stop requiring the old takeoff once the bot is in flight.
		return AgPBJump::SupportsMarkedEndpoints( from, to,
			( m_Paths[from].flags & AgPB_WP_FALLCHECK ) != 0,
			( m_Paths[to].flags & AgPB_WP_FALLCHECK ) != 0, jumpAirborne,
			[this]( int waypoint ) { return PointHasGroundSupport( waypoint ); } );
	}
	const int first = MIN( from, to );
	const int last = MAX( from, to );
	if ( gpGlobals == NULL ) return ProbeWaypointSupport( m_Paths[first].origin, m_Paths[last].origin );

	// Both directions and all bots share one observation per server tick.
	if ( m_iGroundSupportTick != gpGlobals->tickcount )
	{
		m_GroundSupport.RemoveAll();
		m_iGroundSupportTick = gpGlobals->tickcount;
	}
	const int key = first * AgPB_WP_MAX + last;
	const int cached = m_GroundSupport.Find( key );
	if ( cached != m_GroundSupport.InvalidIndex() ) return m_GroundSupport[cached];

	const bool supported = ProbeWaypointSupport( m_Paths[first].origin, m_Paths[last].origin );
	m_GroundSupport.Insert( key, supported );
	return supported;
}

/**
 * 从 iFrom 走到 iTo 的代价。返回 false = 这条边不能走。
 *
 * EBot 把代价分成 GF_CostNormal / GF_CostCareful / GF_CostRusher 三套人格
 * （navigate.cpp:1173-1445），区别只在 AVOID/LADDER/CROUCH/DJUMP 的取舍上。
 * 我们先只留一套"稳妥版"：LADDER 和 CROUCH 都 ×2（Normal 只给 LADDER ×2、
 * Careful 给 CROUCH ×2），这样 A* 会优先走好走的路，但不是不能走。
 *
 * 注意 EBot 的 cost 是对**邻居**（它函数签名里的 parent 参数）判断的，
 * 所以这里也只看 iTo 的标志位。
 */
bool CAgPBWaypoints::GetLinkCost( int iFrom, int iTo, unsigned int uLinkFlags, float &flCost ) const
{
	if ( uLinkFlags & AgPB_PATH_DOUBLE )
		return false;      // 需要队友叠罗汉
	if ( uLinkFlags & AgPB_PATH_TRANSIT_EXIT )
		return false;      // 由载具控制根据当前姿态选择
	if ( ( m_Paths[iFrom].flags & AgPB_WP_TRANSPORT ) != 0 && GetTransport( iFrom ) == NULL )
		return false;
	if ( ( m_Paths[iTo].flags & AgPB_WP_TRANSPORT ) != 0 &&
	     !AgPB_TransportAtDeparture( AgPB_Bots().EngineContext(), iTo ) )
		return false;
	if ( !LinkHasGroundSupport( iFrom, iTo, uLinkFlags ) ) return false;

	const AgPBPath &from = m_Paths[iFrom];
	const AgPBPath &to = m_Paths[iTo];

	flCost = ( to.origin - from.origin ).Length();

	if ( to.flags & AgPB_WP_LADDER )
		flCost *= 2.0f;

	if ( to.flags & AgPB_WP_CROUCH )
		flCost *= 2.0f;

	return true;
}

bool CAgPBWaypoints::FindPath( int iStart, int iGoal, CUtlVector< int > &outPath,
                                int iTeam, int iAvoidWaypoint, int allowedTransport,
                                int ebotBotIndex, float *pathCost, AgPBBlockedApproach *approach )
{
	outPath.RemoveAll();
	if ( pathCost != NULL ) *pathCost = AgPBZE::Unreachable;

	if ( !IsValid( iStart ) || !IsValid( iGoal ) )
		return false;
	const auto allowsTransport = [&]( int waypoint ) {
		return allowedTransport == AgPB_AnyTransport || waypoint == allowedTransport ||
			( m_Paths[waypoint].flags & AgPB_WP_TRANSPORT ) == 0;
	};
	if ( !allowsTransport( iStart ) || !allowsTransport( iGoal ) ) return false;

	if ( iStart == iGoal )
	{
		outPath.AddToTail( iStart );
		if ( pathCost != NULL ) *pathCost = 0.0f;
		return true;
	}

	const int nCount = m_Paths.Count();
	// CS-EBOT's worker uses seeded A* through 2048 waypoints. Its larger
	// graphs skip the random multiplier as does AgPB's ordinary path query.
	const bool randomize = ebotBotIndex >= 0 && nCount <= 2048;
	std::uint32_t seed = static_cast<std::uint32_t>( ebotBotIndex ) + 42u;

	// EBot 的 AStar 结构（navigate.cpp:1446）
	struct AgPBPathNode
	{
		float g;
		float f;
		short parent;
		bool  isClosed;
	};

	CUtlVector< AgPBPathNode > nodes;
	nodes.SetSize( nCount );

	for ( int i = 0; i < nCount; ++i )
	{
		nodes[i].g = 0.0f;
		nodes[i].f = 0.0f;
		nodes[i].parent = -1;
		nodes[i].isClosed = false;
	}

	// 启发式：欧氏距离（EBot 没算距离矩阵时用的就是 HF_Distance）。
	// EBot 有矩阵时换成 HF_Matrix（沿图的路径距离），那只是让 A* 少展开几个点，
	// 结果是同一条最短路，所以先不背 128MB 的矩阵。
	const Vector vGoal = m_Paths[iGoal].origin;

	nodes[iStart].g = 0.0f;
	nodes[iStart].f = ( m_Paths[iStart].origin - vGoal ).Length();

	CAgPBWaypointHeap heap;

	// 堆不维护 decrease-key，同一个点可能被压进多次（弹出时用 isClosed 过滤），
	// 上界是 起点 + 每条边一次松弛 = 点数 * (最大连边数 + 1)。
	if ( !heap.Setup( nCount * ( AgPB_WP_MAX_PATH_INDEX + 1 ) + 1 ) )
		return false;

	struct Cut { int from, to; };
	CUtlVector<Cut> cuts;
	heap.Insert( iStart, nodes[iStart].f );

	while ( !heap.IsEmpty() )
	{
		const int iCurrent = heap.RemoveLowest();

		if ( iCurrent == iGoal )
		{
			// 回溯 + 反转，和 EBot 一样
			for ( int i = iCurrent; IsValid( i ); i = (int)nodes[i].parent )
				outPath.AddToTail( i );

			outPath.Reverse();
			if ( pathCost != NULL ) *pathCost = nodes[iCurrent].g;
			return true;
		}

		if ( nodes[iCurrent].isClosed )
			continue;

		nodes[iCurrent].isClosed = true;

		const AgPBPath &path = m_Paths[iCurrent];

		for ( int s = 0; s < AgPB_WP_MAX_PATH_INDEX; ++s )
		{
			const int iNext = path.index[s];

			if ( !IsValid( iNext ) )
				continue;

			if ( iNext == iAvoidWaypoint || !allowsTransport( iNext ) )
				continue;

			if ( !IsWaypointPassable( iNext, iTeam ) )
				continue;

			float flCost = 0.0f;

			if ( !GetLinkCost( iCurrent, iNext, path.connectionFlags[s], flCost ) )
			{
				// A missing jump landing may depend on a remote switch.
				// Keep only the reachable side. Never authorize the jump.
				const unsigned int leg = path.connectionFlags[s];
				if ( approach && !approach->path.Count() && !nodes[iNext].isClosed &&
				     ( !leg || ( leg == AgPB_PATH_JUMP && ( m_Paths[iNext].flags & AgPB_WP_FALLCHECK ) ) ) &&
				     RequiresGroundSupport( iCurrent, iNext, leg ) )
					cuts.AddToTail( Cut{ iCurrent, iNext } );
				continue;
			}
			if ( randomize )
				flCost *= AgPBZE::RandomPathCostMultiplier( seed );

			const float flG = nodes[iCurrent].g + flCost;
			const float flF = flG + ( m_Paths[iNext].origin - vGoal ).Length();

			// f == 0 当"还没来过"，照抄 EBot
			if ( !nodes[iNext].isClosed && ( nodes[iNext].f == 0.0f || nodes[iNext].f > flF ) )
			{
				nodes[iNext].parent = (short)iCurrent;
				nodes[iNext].g = flG;
				nodes[iNext].f = flF;
				heap.Insert( iNext, flF );
			}
		}
	}

	if ( !approach ) return false;
	if ( !approach->exhausted.Count() )
	{
		approach->exhausted.SetSize( nCount );
		Q_memset( approach->exhausted.Base(), 0, nCount );
	}
	for ( int i = 0; i < nCount; ++i )
		if ( nodes[i].isClosed ) approach->exhausted[i] = 1;

	// Only now do we know a cut was not bypassed by a live alternate path.
	int stop = -1;
	float best = AgPBZE::Unreachable;
	for ( int j = 0; j < cuts.Count(); ++j )
	{
		const Cut link = cuts[j];
		if ( nodes[link.to].isClosed ) continue;
		const float onward = approach->distances.To( iGoal, link.to );
		const float score = nodes[link.from].g + ( m_Paths[link.to].origin - m_Paths[link.from].origin ).Length() + onward;
		if ( score >= best || onward >= approach->distances.To( iGoal, link.from ) ) continue;
		stop = link.from;
		approach->next = link.to;
		best = score;
	}
	if ( stop >= 0 )
	{
		for ( int i = stop; IsValid( i ); i = nodes[i].parent )
			approach->path.AddToTail( i );
		approach->path.Reverse();
	}
	return false;
}

void CAgPBWaypoints::ComputeDistances( int iSource, CUtlVector< float > &vecDist,
                                       CUtlVector< short > &vecParent,
                                       int iTeam, int iAvoidWaypoint )
{
	const int nCount = m_Paths.Count();

	vecDist.SetSize( nCount );
	vecParent.SetSize( nCount );

	for ( int i = 0; i < nCount; ++i )
	{
		vecDist[i] = AgPB_WP_DIST_INF;
		vecParent[i] = -1;
	}

	if ( !IsValid( iSource ) )
		return;

	CUtlVector< unsigned char > visited;
	visited.SetSize( nCount );

	for ( int i = 0; i < nCount; ++i )
		visited[i] = 0;

	CAgPBWaypointHeap heap;

	if ( !heap.Setup( nCount * ( AgPB_WP_MAX_PATH_INDEX + 1 ) + 1 ) )
		return;

	vecDist[iSource] = 0.0f;
	heap.Insert( iSource, 0.0f );

	while ( !heap.IsEmpty() )
	{
		const int iCurrent = heap.RemoveLowest();

		if ( visited[iCurrent] )
			continue;

		visited[iCurrent] = 1;

		const AgPBPath &path = m_Paths[iCurrent];

		for ( int s = 0; s < AgPB_WP_MAX_PATH_INDEX; ++s )
		{
			const int iNext = path.index[s];

			if ( !IsValid( iNext ) || visited[iNext] )
				continue;

			if ( iNext == iAvoidWaypoint )
				continue;

			if ( !IsWaypointPassable( iNext, iTeam ) )
				continue;

			float flCost = 0.0f;

			if ( !GetLinkCost( iCurrent, iNext, path.connectionFlags[s], flCost ) )
				continue;

			const float flNew = vecDist[iCurrent] + flCost;

			if ( flNew < vecDist[iNext] )
			{
				vecDist[iNext] = flNew;
				vecParent[iNext] = (short)iCurrent;
				heap.Insert( iNext, flNew );
			}
		}
	}
}

float CAgPBWaypoints::PathDistance( int iFrom, int iTo, int iTeam, int iAvoidWaypoint )
{
	if ( !IsValid( iFrom ) || !IsValid( iTo ) )
		return AgPB_WP_DIST_INF;

	if ( iFrom == iTo )
		return 0.0f;

	CUtlVector< float > vecDist;
	CUtlVector< short > vecParent;

	ComputeDistances( iFrom, vecDist, vecParent, iTeam, iAvoidWaypoint );

	return vecDist[iTo];
}

// ---------------------------------------------------------------------------
// 存盘
// ---------------------------------------------------------------------------
//
// 格式（全部小端，字段逐个 Put / Get）：
//   u32 magic 'AGPB'   u32 version   u32 count
//   char[32] mapname   char[32] author
//   count × {
//       float x,y,z  |  u32 flags  |  u8 radius  u8 mesh
//       8 x i16 index | 8 x u16 connectionFlags | float gravity
//       v2 only: 8 x Vector connectionVelocity (XYZ, pre-jump velocity)
//   }
//
// mapname / author 用定长数组 + Put / Get，不用 PutString：
// PutString 会写一个长度前缀，以后想手改文件会很难看。

// The companion binds each record by map, node index and its departure XYZ.
static constexpr unsigned int AgPBTransportMagic = 0x54504741u; // AGPT
static constexpr unsigned int AgPBTransportVersion = 1;
static constexpr int AgPBTransportHeaderSize = 44;
static constexpr int AgPBTransportRecordSize = 104;

static Vector ReadTransportVector( CUtlBuffer &buf )
{
	Vector value;
	value.x = buf.GetFloat();
	value.y = buf.GetFloat();
	value.z = buf.GetFloat();
	return value;
}

static void WriteTransportVector( CUtlBuffer &buf, const Vector &value )
{
	buf.PutFloat( value.x );
	buf.PutFloat( value.y );
	buf.PutFloat( value.z );
}

bool CAgPBWaypoints::LoadTransports( CUtlVector< AgPBPath > &paths, int count ) const
{
	char file[192];
	Q_snprintf( file, sizeof( file ), "addons/AgPB/waypoints/%s.agpt", m_szMapName );
	FileHandle_t fp = s_pFileSystem->Open( file, "rb", "GAME" );
	if ( fp == 0 ) return false;

	const int size = AgPBTransportHeaderSize + count * AgPBTransportRecordSize;
	if ( s_pFileSystem->Size( fp ) != (unsigned int)size )
	{
		s_pFileSystem->Close( fp );
		return false;
	}

	CUtlVector< unsigned char > data;
	data.SetSize( size );
	const int bytesRead = s_pFileSystem->Read( data.Base(), size, fp );
	s_pFileSystem->Close( fp );
	if ( bytesRead != size ) return false;

	CUtlBuffer buf( (const void *)data.Base(), size, CUtlBuffer::READ_ONLY );
	if ( buf.GetUnsignedInt() != AgPBTransportMagic ||
	     buf.GetUnsignedInt() != AgPBTransportVersion ||
	     buf.GetUnsignedInt() != (unsigned int)count ) return false;

	char map[32];
	char expectedMap[32] = { 0 };
	Q_strncpy( expectedMap, m_szMapName, sizeof( expectedMap ) );
	buf.Get( map, sizeof( map ) );
	if ( V_memcmp( map, expectedMap, sizeof( map ) ) != 0 ) return false;

	for ( int record = 0; record < count; ++record )
	{
		const unsigned int index = buf.GetUnsignedInt();
		const Vector departure = ReadTransportVector( buf );
		AgPBTransport transport;
		buf.Get( transport.targetname, sizeof( transport.targetname ) );
		transport.localAnchor = ReadTransportVector( buf );
		transport.arrivalOrigin = ReadTransportVector( buf );
		if ( !buf.IsValid() || index >= (unsigned int)paths.Count() ||
		     !departure.IsValid() || !transport.localAnchor.IsValid() || !transport.arrivalOrigin.IsValid() ||
		     transport.targetname[0] == '\0' || transport.targetname[sizeof( transport.targetname ) - 1] != '\0' )
			return false;

		AgPBPath &node = paths[index];
		if ( ( node.flags & AgPB_WP_TRANSPORT ) == 0 || node.origin != departure ||
		     node.transport.targetname[0] != '\0' ) return false;

		node.transport = transport;
	}
	return true;
}

bool CAgPBWaypoints::SaveTransports() const
{
	for ( int i = 0; i < m_Paths.Count(); ++i )
	{
		if ( ( m_Paths[i].flags & AgPB_WP_TRANSPORT ) != 0 && GetTransport( i ) == NULL )
			return false;
	}
	if ( !HasTransports() ) return true;

	CUtlBuffer buf( AgPBTransportHeaderSize + m_iTransportCount * AgPBTransportRecordSize, 0 );
	buf.PutUnsignedInt( AgPBTransportMagic );
	buf.PutUnsignedInt( AgPBTransportVersion );
	buf.PutUnsignedInt( (unsigned int)m_iTransportCount );
	char map[32] = { 0 };
	Q_strncpy( map, m_szMapName, sizeof( map ) );
	buf.Put( map, sizeof( map ) );
	for ( int i = 0; i < m_Paths.Count(); ++i )
	{
		const AgPBTransport *transport = GetTransport( i );
		if ( transport == NULL ) continue;
		buf.PutUnsignedInt( (unsigned int)i );
		WriteTransportVector( buf, m_Paths[i].origin );
		buf.Put( transport->targetname, sizeof( transport->targetname ) );
		WriteTransportVector( buf, transport->localAnchor );
		WriteTransportVector( buf, transport->arrivalOrigin );
	}

	char file[192];
	Q_snprintf( file, sizeof( file ), "addons/AgPB/waypoints/%s.agpt", m_szMapName );
	return s_pFileSystem->WriteFile( file, "GAME", buf );
}

bool CAgPBWaypoints::Save()
{
	if ( s_pFileSystem == NULL )
	{
		SetStatus( "no IFileSystem" );
		return false;
	}

	if ( m_szFile[0] == '\0' )
	{
		SetStatus( "no map name" );
		return false;
	}

	CUtlBuffer buf( 4096, 0 );
	unsigned int version = m_FileVersion;
	for ( int i = 0; i < m_Paths.Count(); ++i )
		for ( int slot = 0; slot < AgPB_WP_MAX_PATH_INDEX; ++slot )
		{
			const Vector &velocity = m_Paths[i].connectionVelocity[slot];
			if ( !ValidJumpVelocity( velocity ) ) { SetStatus( "invalid jump velocity" ); return false; }
			if ( velocity.LengthSqr() != 0.0f ) version = 2;
		}

	buf.PutUnsignedInt( AgPB_WP_MAGIC );
	buf.PutUnsignedInt( version );
	buf.PutUnsignedInt( (unsigned int)m_Paths.Count() );

	char szMap[32] = { 0 };
	Q_strncpy( szMap, m_szMapName, sizeof( szMap ) );
	buf.Put( szMap, sizeof( szMap ) );

	char szAuthor[32] = { 0 };
	Q_strncpy( szAuthor, AgPB_WaypointAuthor, sizeof( szAuthor ) );
	buf.Put( szAuthor, sizeof( szAuthor ) );

	for ( int i = 0; i < m_Paths.Count(); ++i )
	{
		const AgPBPath &p = m_Paths[i];

		buf.PutFloat( p.origin.x );
		buf.PutFloat( p.origin.y );
		buf.PutFloat( p.origin.z );

		buf.PutUnsignedInt( p.flags );
		buf.PutUnsignedChar( p.radius );
		buf.PutUnsignedChar( p.mesh );

		for ( int s = 0; s < AgPB_WP_MAX_PATH_INDEX; ++s )
			buf.PutShort( p.index[s] );

		for ( int s = 0; s < AgPB_WP_MAX_PATH_INDEX; ++s )
			buf.PutUnsignedShort( p.connectionFlags[s] );

		buf.PutFloat( p.gravity );
		if ( version >= 2 )
			for ( int slot = 0; slot < AgPB_WP_MAX_PATH_INDEX; ++slot )
				for ( int axis = 0; axis < 3; ++axis ) buf.PutFloat( p.connectionVelocity[slot][axis] );
	}

	s_pFileSystem->CreateDirHierarchy( "addons/AgPB/waypoints", "GAME" );

	if ( !SaveTransports() )
	{
		SetStatus( "could not save transport bindings; check the matching .agpt" );
		return false;
	}

	if ( !s_pFileSystem->WriteFile( m_szFile, "GAME", buf ) )
	{
		SetStatus( "WriteFile failed (see console for FS errors)" );
		return false;
	}

	char szMsg[176];
	m_FileVersion = version;
	if ( HasTransports() )
		Q_snprintf( szMsg, sizeof( szMsg ), "saved %d point(s), %d link(s), %d transport(s) -> %s",
		            m_Paths.Count(), LinkCount(), m_iTransportCount, m_szFile );
	else
		Q_snprintf( szMsg, sizeof( szMsg ), "saved %d point(s), %d link(s) -> %s",
		            m_Paths.Count(), LinkCount(), m_szFile );
	SetStatus( szMsg );

	return true;
}

bool CAgPBWaypoints::Load()
{
	if ( s_pFileSystem == NULL )
	{
		SetStatus( "no IFileSystem" );
		return false;
	}

	if ( m_szFile[0] == '\0' )
	{
		SetStatus( "no map name" );
		return false;
	}

	FileHandle_t fp = s_pFileSystem->Open( m_szFile, "rb", "GAME" );

	if ( fp == 0 )
	{
		SetStatus( "no waypoint file for this map yet (use agpb_wp_save to create one)" );
		return false;
	}

	const int nSize = (int)s_pFileSystem->Size( fp );

	if ( nSize <= 64 )
	{
		s_pFileSystem->Close( fp );
		SetStatus( "waypoint file too small" );
		return false;
	}

	// 先整块读进来，再用只读 CUtlBuffer 解析 —— 比 ReadFile(CUtlBuffer&)
	// 那条"最优 IO"路径（会按对齐搬动读写下标）确定得多。
	CUtlVector< unsigned char > data;
	data.SetSize( nSize );

	const int nRead = s_pFileSystem->Read( data.Base(), nSize, fp );

	s_pFileSystem->Close( fp );

	if ( nRead != nSize )
	{
		SetStatus( "short read" );
		return false;
	}

	CUtlBuffer buf( (const void *)data.Base(), nSize, CUtlBuffer::READ_ONLY );

	const unsigned int iMagic = buf.GetUnsignedInt();
	const unsigned int iVersion = buf.GetUnsignedInt();

	if ( !buf.IsValid() || iMagic != AgPB_WP_MAGIC )
	{
		SetStatus( "bad waypoint file magic (not an .agpw?)" );
		return false;
	}

	if ( iVersion != 1 && iVersion != AgPB_WP_VERSION )
	{
		char szMsg[128];
		Q_snprintf( szMsg, sizeof( szMsg ),
		            "unsupported waypoint file version %u (this build expects %u)",
		            iVersion, (unsigned int)AgPB_WP_VERSION );
		SetStatus( szMsg );
		return false;
	}

	const unsigned int iCount = buf.GetUnsignedInt();

	if ( !buf.IsValid() || iCount > AgPB_WP_MAX )
	{
		SetStatus( "bad waypoint count" );
		return false;
	}
	const unsigned int recordSize = iVersion == 1 ? 54 : 150;
	if ( nSize < 76 || iCount > ( (unsigned int)nSize - 76 ) / recordSize )
	{ SetStatus( "waypoint file truncated" ); return false; }

	char szMap[32] = { 0 };
	char szAuthor[32] = { 0 };
	buf.Get( szMap, sizeof( szMap ) );
	buf.Get( szAuthor, sizeof( szAuthor ) );

	CUtlVector< AgPBPath > loaded;
	loaded.EnsureCapacity( (int)iCount );
	int transportCount = 0;

	for ( unsigned int i = 0; i < iCount && buf.IsValid(); ++i )
	{
		AgPBPath p;

		p.origin.x = buf.GetFloat();
		p.origin.y = buf.GetFloat();
		p.origin.z = buf.GetFloat();

		p.flags = buf.GetUnsignedInt();
		if ( ( p.flags & AgPB_WP_TRANSPORT ) != 0 ) ++transportCount;
		V_memset( p.transport.targetname, 0, sizeof( p.transport.targetname ) );
		p.transport.localAnchor.Init();
		p.transport.arrivalOrigin.Init();
		p.radius = buf.GetUnsignedChar();
		p.mesh = buf.GetUnsignedChar();

		for ( int s = 0; s < AgPB_WP_MAX_PATH_INDEX; ++s )
			p.index[s] = buf.GetShort();

		for ( int s = 0; s < AgPB_WP_MAX_PATH_INDEX; ++s )
			p.connectionFlags[s] = buf.GetUnsignedShort();

		p.gravity = buf.GetFloat();
		for ( int slot = 0; slot < AgPB_WP_MAX_PATH_INDEX; ++slot )
		{
			p.connectionVelocity[slot].Init();
			if ( iVersion >= 2 )
				for ( int axis = 0; axis < 3; ++axis ) p.connectionVelocity[slot][axis] = buf.GetFloat();
			if ( !ValidJumpVelocity( p.connectionVelocity[slot] ) )
			{ SetStatus( "invalid jump velocity in waypoint file" ); return false; }
		}
		if ( !p.origin.IsValid() || !IsFinite( p.gravity ) )
		{ SetStatus( "non-finite waypoint data" ); return false; }

		if ( !buf.IsValid() )
			break;

		loaded.AddToTail( p );
	}

	if ( !buf.IsValid() || (unsigned int)loaded.Count() != iCount )
	{
		SetStatus( "waypoint file truncated" );
		return false;
	}
	char expectedMap[32] = { 0 };
	Q_strncpy( expectedMap, m_szMapName, sizeof( expectedMap ) );
	const bool transportLoaded = transportCount == 0 ||
		( V_memcmp( szMap, expectedMap, sizeof( szMap ) ) == 0 && LoadTransports( loaded, transportCount ) );
	if ( !transportLoaded )
	{
		for ( int i = 0; i < loaded.Count(); ++i ) loaded[i].transport.targetname[0] = '\0';
	}
	++m_Revision;
	m_Paths.Swap( loaded );
	m_iTransportCount = transportLoaded ? transportCount : 0;
	m_GroundSupport.RemoveAll();
	m_FileVersion = iVersion;

	char szMsg[176];
	if ( transportCount != 0 )
		Q_snprintf( szMsg, sizeof( szMsg ), "loaded %d point(s), %d link(s), %d transport(s)%s from %s",
		            m_Paths.Count(), LinkCount(), m_iTransportCount,
		            transportLoaded ? "" : " (missing/invalid .agpt)", m_szFile );
	else
		Q_snprintf( szMsg, sizeof( szMsg ), "loaded %d point(s), %d link(s) from %s",
		            m_Paths.Count(), LinkCount(), m_szFile );
	SetStatus( szMsg );

	return true;
}

// ---------------------------------------------------------------------------
// 显示 / 菜单用的名字表（对应 EBot 的 GetWaypointInfo）
// ---------------------------------------------------------------------------

struct AgPBWaypointFlagNameEntry
{
	unsigned int uFlag;
	const char  *pszName;
};

// 顺序 = 菜单里的显示顺序，也是状态串的拼接顺序
static const AgPBWaypointFlagNameEntry s_WaypointFlagNames[] =
{
	{ AgPB_WP_CAMP,      "CAMP" },
	{ AgPB_WP_HUMAN_START,  "ZMHMCAMP" },
	{ AgPB_WP_GOAL,      "GOAL" },
	{ AgPB_WP_RESCUE,    "RESCUE" },
	{ AgPB_WP_AVOID,     "AVOID" },
	{ AgPB_WP_USEBUTTON, "USEBUTTON" },
	{ AgPB_WP_LADDER,    "LADDER" },
	{ AgPB_WP_CROUCH,    "CROUCH" },
	{ AgPB_WP_JUMP,      "JUMP" },
	{ AgPB_WP_LIFT,      "LIFT" },
	{ AgPB_WP_FALLCHECK, "FALLCHECK" },
	{ AgPB_WP_FALLRISK,  "FALLRISK" },
	{ AgPB_WP_HELICOPTER, "HELICOPTER" },
	{ AgPB_WP_TRANSPORT, "TRANSPORT" },
	{ AgPB_WP_SNIPER,    "SNIPER" },
	{ AgPB_WP_TERRORIST, "T" },
	{ AgPB_WP_COUNTER,   "CT" },
	{ AgPB_WP_DJUMP,     "DJUMP" },
	{ AgPB_WP_CROSSING,  "CROSSING" },
};

const char *AgPB_WaypointFlagName( unsigned int uFlag )
{
	for ( int i = 0; i < (int)ARRAYSIZE( s_WaypointFlagNames ); ++i )
	{
		if ( s_WaypointFlagNames[i].uFlag == uFlag )
			return s_WaypointFlagNames[i].pszName;
	}

	return NULL;
}

unsigned int AgPB_WaypointFlagByName( const char *pszName )
{
	if ( pszName == NULL || pszName[0] == '\0' )
		return 0;

	for ( int i = 0; i < (int)ARRAYSIZE( s_WaypointFlagNames ); ++i )
	{
		if ( V_stricmp( s_WaypointFlagNames[i].pszName, pszName ) == 0 )
			return s_WaypointFlagNames[i].uFlag;
	}

	return 0;
}

void AgPB_WaypointFlagsString( unsigned int uFlags, char *pszOut, int iMaxLen )
{
	if ( pszOut == NULL || iMaxLen <= 0 )
		return;

	pszOut[0] = '\0';

	bool bAny = false;

	for ( int i = 0; i < (int)ARRAYSIZE( s_WaypointFlagNames ); ++i )
	{
		if ( ( uFlags & s_WaypointFlagNames[i].uFlag ) == 0 )
			continue;

		if ( bAny )
			Q_strncat( pszOut, "|", iMaxLen );

		Q_strncat( pszOut, s_WaypointFlagNames[i].pszName, iMaxLen );

		bAny = true;
	}

  if ( !bAny )
    Q_strncpy( pszOut, "none", iMaxLen );
}

// ---------------------------------------------------------------------------
// 视线 / hull trace（编辑器、几何判定、绘制共用）
// ---------------------------------------------------------------------------

// 体积尺寸见 waypoint.h 顶部那段注释（CS:S 的站立 62 / 蹲姿 45，原点在脚下）
enum AgPBHullKind
{
	AgPB_HULL_POINT = 0,
	AgPB_HULL_DUCK,
};

// [game-diff] 碰撞体积规格（用户指出的第 1 条差异）：
//   CS:CZS（当前项目）—— 引擎有 `sv_cs_use_legacy_viewvectors`，同时支持两套：
//                        1 = 老 CS:S（62/45），0 = CS:GO 风格（72/54）；
//   CSS / CS:GO        —— 都没有这个 convar，各自固定一套，编译期直接定死。
#if defined( AGPB_GAME_CSCZS )
	#define AgPB_HULLMODE_CONVAR "sv_cs_use_legacy_viewvectors"
#endif

// 当前生效的尺寸（AgPB_RefreshHullSize 里刷新）
static float s_flHullStandZ = AgPB_HULL_STAND_Z_CSS;
static float s_flHullDuckZ  = AgPB_HULL_DUCK_Z_CSS;
static float s_flNextHullRefresh = 0.0f;

/**
 * 判定当前用的体积规格（0 = 自动 / 1 = 老 CS:S（62/45）/ 2 = CS:GO 风格（72/54））。
 *
 * 自动模式按目标游戏走编译期分支（[game-diff]，见 game_target.h）：
 *   CS:CZS —— ① 量真人玩家的碰撞盒；② 引擎开关 `sv_cs_use_legacy_viewvectors`；
 *             ③ 都没有就按老 CS:S 算；
 *   CSS    —— 固定老 CS:S 规格（62/45）；
 *   CS:GO  —— 固定 CS:GO 规格（72/54）。
 * convar `agpb_wp_hullmode` 仍可强制 1 / 2（调试用）。半秒刷一次就够。
 */
static void AgPB_RefreshHullSize()
{
	if ( gpGlobals != NULL && gpGlobals->curtime < s_flNextHullRefresh )
		return;

	s_flNextHullRefresh = ( ( gpGlobals != NULL ) ? gpGlobals->curtime : 0.0f ) + 0.5f;

	int iMode = agpb_wp_hullmode.GetInt();

	if ( iMode == 0 )
	{
#if defined( AGPB_GAME_CSS )
		// [game-diff] CSS：没有 sv_cs_use_legacy_viewvectors，固定老 CS:S 规格
		iMode = 1;
#elif defined( AGPB_GAME_CSGO )
		// [game-diff] CS:GO：没有 sv_cs_use_legacy_viewvectors，固定 CS:GO 规格
		iMode = 2;
#else
		// [game-diff] CS:CZS：引擎同时支持两套碰撞规格
		// ① 真人玩家的碰撞盒：站立 62/72、蹲着 45/54，四个值互不重叠
		edict_t *pHost = AgPB_FindHost();

		if ( pHost != NULL )
		{
			ICollideable *pColl = pHost->GetCollideable();

			if ( pColl != NULL )
			{
				const float flHeight = pColl->OBBMaxs().z - pColl->OBBMins().z;

				if ( flHeight > 71.0f )
					iMode = 2;              // 72：CS:GO 风格（站立）
				else if ( flHeight > 61.0f )
					iMode = 1;              // 62：老 CS:S（站立）
				else if ( flHeight > 53.0f )
					iMode = 2;              // 54：CS:GO 风格（蹲着）
				else if ( flHeight > 44.0f )
					iMode = 1;              // 45：老 CS:S（蹲着）
			}
		}

		// ② 引擎开关
		if ( iMode == 0 )
		{
			ConVar *pLegacy = ( icvar != NULL ) ? icvar->FindVar( AgPB_HULLMODE_CONVAR ) : NULL;

			if ( pLegacy != NULL )
				iMode = pLegacy->GetBool() ? 1 : 2;
			else
				iMode = 1;                  // ③ 没有这个 convar → 就按老 CS:S 的算
		}
#endif
	}

	if ( iMode == 2 )
	{
		s_flHullStandZ = AgPB_HULL_STAND_Z_CSGO;
		s_flHullDuckZ  = AgPB_HULL_DUCK_Z_CSGO;
	}
	else
	{
		s_flHullStandZ = AgPB_HULL_STAND_Z_CSS;
		s_flHullDuckZ  = AgPB_HULL_DUCK_Z_CSS;
	}
}

float AgPB_HullStandHeight()
{
	AgPB_RefreshHullSize();
	return s_flHullStandZ;
}

float AgPB_HullDuckHeight()
{
	AgPB_RefreshHullSize();
	return s_flHullDuckZ;
}

class CAgPBWaypointTraceFilter : public CTraceFilter
{
public:
	CAgPBWaypointTraceFilter( IHandleEntity *pIgnore ) : m_pIgnore( pIgnore ) {}

	virtual bool ShouldHitEntity( IHandleEntity *pEntity, int contentsMask )
	{
		return ( pEntity != m_pIgnore );
	}

private:
	IHandleEntity *m_pIgnore;
};

static IHandleEntity *AgPB_EdictHandleEntity( edict_t *pEdict )
{
	if ( pEdict == NULL || pEdict->IsFree() || pEdict->GetUnknown() == NULL )
		return NULL;

	IServerNetworkable *pNet = pEdict->GetNetworkable();

	if ( pNet == NULL )
		return NULL;

	return pNet->GetEntityHandle();
}

static void AgPB_Trace( const Vector &vStart, const Vector &vEnd, int iHull,
                        edict_t *pIgnore, trace_t &tr )
{
	Ray_t ray;

	if ( iHull == AgPB_HULL_DUCK )
	{
		ray.Init( vStart, vEnd,
		          Vector( -AgPB_HULL_RADIUS, -AgPB_HULL_RADIUS, 0.0f ),
		          Vector(  AgPB_HULL_RADIUS,  AgPB_HULL_RADIUS, AgPB_HullDuckHeight() ) );
	}
	else
		ray.Init( vStart, vEnd );

	CAgPBWaypointTraceFilter filter( AgPB_EdictHandleEntity( pIgnore ) );

	enginetrace->TraceRay( ray, MASK_PLAYERSOLID, &filter, &tr );
}

bool AgPB_TraceClear( const Vector &vStart, const Vector &vEnd, edict_t *pIgnore )
{
	if ( enginetrace == NULL )
		return true;

	trace_t tr;
	AgPB_Trace( vStart, vEnd, AgPB_HULL_POINT, pIgnore, tr );

	return ( tr.fraction >= 1.0f );
}

bool AgPB_TraceHullClear( const Vector &vStart, const Vector &vEnd, edict_t *pIgnore )
{
	if ( enginetrace == NULL )
		return true;

	trace_t tr;
	AgPB_Trace( vStart, vEnd, AgPB_HULL_DUCK, pIgnore, tr );

	return ( tr.fraction >= 1.0f );
}

bool AgPB_TraceHitsDoor( const Vector &vStart, const Vector &vEnd, edict_t *pIgnore )
{
	if ( enginetrace == NULL || gameents == NULL )
		return false;

	trace_t tr;
	AgPB_Trace( vStart, vEnd, AgPB_HULL_POINT, pIgnore, tr );

	if ( tr.m_pEnt == NULL )
		return false;

	edict_t *pEdict = gameents->BaseEntityToEdict( tr.m_pEnt );

	if ( pEdict == NULL )
		return false;

	const char *pszClass = AgPB_EntityClassName( pEdict );

	if ( pszClass == NULL )
		return false;

	return ( V_stricmp( pszClass, "func_door" ) == 0 ||
	         V_stricmp( pszClass, "func_door_rotating" ) == 0 );
}

/** 这个位置上是不是水（EBot 用 POINT_CONTENTS 判，这里走引擎的点内容查询）。 */
static bool AgPB_PointInWater( const Vector &vPoint )
{
	if ( enginetrace == NULL )
		return false;

	return ( ( enginetrace->GetPointContents( vPoint, NULL ) & CONTENTS_WATER ) != 0 );
}

/** EBot 在 IsNodeReachable 里把 func_wall / func_illusionary 当"能站过去"。 */
static bool AgPB_TraceHitIsNonSolid( const trace_t &tr )
{
	if ( tr.m_pEnt == NULL || gameents == NULL )
		return false;

	edict_t *pEdict = gameents->BaseEntityToEdict( tr.m_pEnt );

	if ( pEdict == NULL )
		return false;

	const char *pszClass = AgPB_EntityClassName( pEdict );

	if ( pszClass == NULL )
		return false;

	return ( V_stricmp( pszClass, "func_illusionary" ) == 0 ||
	         V_stricmp( pszClass, "func_wall" ) == 0 );
}

/**
 * 命中的实体算不算"能穿过去的"（EBot IsEntityWalkable，support.cpp:667）：
 * 门可以（等它开/推它），func_wall / func_illusionary 明确不算。
 * 可破坏物那条 EBot 还要看 takedamage，这里先不跟（够用）。
 */
static bool AgPB_TraceEntityWalkable( const trace_t &tr )
{
	if ( tr.m_pEnt == NULL || gameents == NULL )
		return false;

	edict_t *pEdict = gameents->BaseEntityToEdict( tr.m_pEnt );

	if ( pEdict == NULL )
		return false;

	const char *pszClass = AgPB_EntityClassName( pEdict );

	if ( pszClass == NULL )
		return false;

	if ( V_stricmp( pszClass, "func_wall" ) == 0 || V_stricmp( pszClass, "func_illusionary" ) == 0 )
		return false;

	return ( V_stricmp( pszClass, "func_door" ) == 0 ||
	         V_stricmp( pszClass, "func_door_rotating" ) == 0 );
}

/**
 * "可走"清线：撞到可穿实体（门）就把它加进忽略列表、从命中点后面 5 单位继续扫，
 * 最多 64 次（死循环检测照 EBot：同一个实体连着撞两次就放弃）。
 * 移植 EBot support.cpp:687 IsWalkableLineClear / :723 IsWalkableHullClear。
 */
static bool AgPB_WalkableClear( const Vector &vFrom, const Vector &vTo, int iHull, edict_t *pIgnore )
{
	if ( enginetrace == NULL )
		return true;

	Vector vUseFrom = vFrom;
	edict_t *pIgnoreEnt = pIgnore;
	edict_t *pPrev = pIgnore;

	for ( int i = 0; i < 64; ++i )
	{
		trace_t tr;
		AgPB_Trace( vUseFrom, vTo, iHull, pIgnoreEnt, tr );

		if ( tr.fraction >= 1.0f )
			return true;

		if ( !AgPB_TraceEntityWalkable( tr ) )
			return false;

		edict_t *pHit = gameents->BaseEntityToEdict( tr.m_pEnt );

		if ( pHit == NULL || pHit == pPrev )
			return false;

		pPrev = pIgnoreEnt;
		pIgnoreEnt = pHit;

		Vector vDir = vTo - vFrom;
		VectorNormalize( vDir );
		vUseFrom = tr.endpos + vDir * 5.0f;
	}

	return false;
}

/**
 * 这条边是不是必须跳 —— 移植 EBot Waypoint::MustJump（waypoint.cpp:3076）。
 */
bool CAgPBWaypoints::MustJump( const Vector &vStart, const Vector &vEnd, edict_t *pIgnore ) const
{
	if ( enginetrace == NULL )
		return false;

	const Vector vCenter = ( vStart + vEnd ) * 0.5f;

	// 三点都在水里 → 能游上去，不用跳
	if ( AgPB_PointInWater( vStart ) && AgPB_PointInWater( vCenter ) && AgPB_PointInWater( vEnd ) )
		return false;

	// 1) 头高体积直接从起点扫到终点：被挡就是要跳（有台阶/箱体之类）
	if ( !AgPB_TraceHullClear( vStart, vEnd, pIgnore ) )
		return true;

	// 2) 中点上空"一个跳跃高度"内没有地面 → 中间是空的（跨沟/跨落差），也要跳
	//    （CS:S 站立跳 57、蹲跳 42，见 waypoint.h 顶部注释；agpb_wp_maxjump 默认 57）
	trace_t tr;
	AgPB_Trace( vCenter, vCenter - Vector( 0.0f, 0.0f, agpb_wp_maxjump.GetFloat() ),
	            AgPB_HULL_DUCK, pIgnore, tr );

	if ( tr.fraction >= 1.0f )
		return true;

	return false;
}

/**
 * 这条边"人走得过去吗" —— 移植 EBot Waypoint::IsNodeReachable（waypoint.cpp:2971）。
 */
bool CAgPBWaypoints::IsNodeReachable( const Vector &vStart, const Vector &vEnd, float flMaxDist,
                                      edict_t *pIgnore ) const
{
	if ( enginetrace == NULL )
		return true;

	// 1) 距离上限（EBot 用 g_autoPathDistance，默认 250）
	if ( ( vStart - vEnd ).LengthSqr() > ( flMaxDist * flMaxDist ) )
		return false;

	// 2) 可走清线（点 trace；撞到门会绕过去重扫）
	if ( !AgPB_WalkableClear( vStart, vEnd, AgPB_HULL_POINT, pIgnore ) )
		return false;

	const Vector vCenter = ( vStart + vEnd ) * 0.5f;

	// 3) 全在水里 → 直接算通
	if ( AgPB_PointInWater( vStart ) && AgPB_PointInWater( vCenter ) && AgPB_PointInWater( vEnd ) )
		return true;

	// 4) 往高处走：高度差不能超过可跳高度，而且中点得能站（不是悬空）
	if ( vEnd.z > vStart.z )
	{
		if ( vEnd.z > vStart.z + agpb_wp_maxjump.GetFloat() )
			return false;

		trace_t tr;
		AgPB_Trace( vCenter + Vector( 0.0f, 0.0f, 1.0f ), vCenter - Vector( 0.0f, 0.0f, 1.0f ),
		            AgPB_HULL_POINT, pIgnore, tr );

		// EBot 这里把 func_illusionary / func_wall 也当"能站"
		if ( tr.fraction >= 1.0f || AgPB_TraceHitIsNonSolid( tr ) )
			return true;

		return false;
	}

	return true;
}

/**
 * 站在 vStart 能不能走到路点的当前世界位置 vEnd —— 移植 EBot Waypoint::Reachable（waypoint.cpp:2934）。
 */
bool CAgPBWaypoints::Reachable( const Vector &vStart, const Vector &vEnd, edict_t *pIgnore ) const
{
	// 1200 单位以内（EBot 的硬编码）
	if ( ( vEnd - vStart ).LengthSqr() > ( 1200.0f * 1200.0f ) )
		return false;

	// 可走体积要通畅（蹲姿体积；EBot 这里用 head_hull，CS:S 的对应物就是 0..45）
	if ( !AgPB_WalkableClear( vStart, vEnd, AgPB_HULL_DUCK, pIgnore ) )
		return false;

	const Vector vCenter = ( vStart + vEnd ) * 0.5f;

	if ( AgPB_PointInWater( vStart ) && AgPB_PointInWater( vCenter ) && AgPB_PointInWater( vEnd ) )
		return true;

	if ( vEnd.z > vStart.z )
	{
		if ( vEnd.z > vStart.z + agpb_wp_maxjump.GetFloat() )
			return false;

		trace_t tr;
		AgPB_Trace( vCenter + Vector( 0.0f, 0.0f, 1.0f ), vCenter - Vector( 0.0f, 0.0f, 1.0f ),
		            AgPB_HULL_POINT, pIgnore, tr );

		if ( tr.fraction >= 1.0f || AgPB_TraceHitIsNonSolid( tr ) )
			return true;

		return false;
	}

	return true;
}
