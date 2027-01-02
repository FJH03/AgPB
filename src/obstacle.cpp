/**
 * AgPB - read-only adaptation of Source ZBot path obstacle detection.
 * Algorithm reference: Valve Corporation / Michael S. Booth (2003),
 * game/server/cstrike/bot/cs_bot_nav.cpp and game/shared/obstacle_pushaway.cpp.
 * AgPB implementation is MITNC-1.0; it uses only public engine interfaces.
 */
#include "ze_entity_io.h"
#include <climits>
#include <unordered_set>
#include <cfloat>
#include <tier1/strtools.h>
#include <tier1/convar.h>
#include <mathlib/mathlib.h>
#include <engine/ICollideable.h>
#include <gametrace.h>
#include <shareddefs.h>
#include <iservernetworkable.h>
#include <toolframework/itoolentity.h>
#include <worldsize.h>

#include "obstacle.h"
#include "prop_avoidance.h"
#include "route_control.h"
#include "waypoint.h"

// Metamod supplies the globals at Load(); avoid querying the manager again.
extern CGlobalVars *gpGlobals;

static const float kNearDistance = 20.0f;
static const float kFarDistance = 300.0f;
static const float kExplosiveLookahead = 1200.0f;
// props_shared.h: PHYSICS_MULTIPLAYER_SOLID; avoid game-internal header dependencies.
static const int kSolidPhysicsMode = 1;
// func_break.h: SF_BREAK_TRIGGER_ONLY.
static const int kBreakTriggerOnly = 0x0001;
// Source ZBot's vertical probe starts above walkable step-height obstacles.
static const float kProbeBottom = 18.1f;

AgPBObstacle::AgPBObstacle()
{
	found = false;
	entity = NULL;
	handle = (uintp)INVALID_EHANDLE_INDEX;
	hitPosition.Init();
	center.Init();
	aimPosition.Init();
	pathDistance = 0.0f;
	waypoint = -1;
	collisionGroup = -1;
	nearProbe = false;
	expanded = false;
	visible = false;
	healthKnown = false;
	health = 0;
	damageKnown = false;
	damage = 0;
	broken = false;
	breakableCandidate = false;
	durableBrush = false;
	explosiveCandidate = false;
	blastRadius = 0.0f;
	kind = "none";
}

static IHandleEntity *EntityHandle( edict_t *entity )
{
	if ( entity == NULL || entity->IsFree() || entity->GetUnknown() == NULL ) return NULL;
	IServerNetworkable *net = entity->GetNetworkable();
	return net != NULL ? net->GetEntityHandle() : NULL;
}

// Read only explicitly reflected integer scalars. Missing fields stay unknown.
static bool ReadInt( edict_t *entity, const char *name, int &value )
{
	const BotNetVar *field = AgPB_FindEntityNetVar( entity, name );
	if ( field == NULL || field->type != DPT_Int )
		return false;
	value = AgPB_ReadNetVarInt( entity, name );
	return true;
}

static bool ReadKeyInt( const BotEngineContext &ctx, edict_t *entity, const char *key, int &value )
{
	CBaseEntity *base = static_cast<CBaseEntity *>( AgPB_EntityBase( entity ) );
	char text[64];
	if ( ctx.pServerTools == NULL || base == NULL ||
	     !ctx.pServerTools->GetKeyValue( base, key, text, sizeof( text ) ) )
		return false;
	// Reject absent/non-numeric values rather than converting them to zero.
	const char *p = text;
	if ( *p == '-' || *p == '+' ) ++p;
	if ( *p < '0' || *p > '9' ) return false;
	while ( *p >= '0' && *p <= '9' ) ++p;
	if ( *p != '\0' ) return false;
	value = Q_atoi( text );
	return true;
}

// The graph is immutable during a map. Resolve every instance by full EHANDLE:
// a point_template can spawn the same Hammer entity at several locations.
namespace
{
AgPBIO::Graph mapIO;
struct Instance { int source; uintp handle; };
std::vector<Instance> instances, switches, passages, floors;
std::vector<uintp> teleports;
std::unordered_set<uintp> activeSweeps, pressedButtons;

// Source exposes the OnPressed output but no replicated "used" field.
// The optional SourceMod observer can acknowledge existing map buttons only.
void ObservePress( IConVar *var, const char *, float )
{
	if ( !gpGlobals || mapIO.buttonGroups.empty() ) return;
	const int index = static_cast<ConVar *>( var )->GetInt();
	if ( index <= gpGlobals->maxClients || index >= gpGlobals->maxEntities ) return;
	for ( const Instance &button : instances )
		if ( NetVar_HandleEntry( button.handle ) == index && mapIO.entities[button.source].type == "func_button" )
			pressedButtons.insert( button.handle );
}

ConVar agpb_ze_pressed( "agpb_ze_pressed", "", FCVAR_GAMEDLL | FCVAR_HIDDEN | FCVAR_DONTRECORD,
	"Observed ZE button output (edict and game tick).", ObservePress );
float nextRefresh = 0.0f;
std::unordered_map<uintp, float> retryAfter;

int MapEntity( const BotEngineContext &ctx, edict_t *entity )
{
	int id = 0;
	if ( !ReadKeyInt( ctx, entity, "hammerid", id ) ) return -1;
	const int source = mapIO.ByHammer( id );
	const char *type = entity->GetClassName();
	return source >= 0 && type != NULL && !V_stricmp( mapIO.entities[source].type.c_str(), type ) ? source : -1;
}

edict_t *LiveEntity( const BotEngineContext &ctx, uintp handle )
{
	if ( !NetVar_HandleIsValid( handle ) ) return NULL;
	const int index = NetVar_HandleEntry( handle );
	if ( index <= 0 || index >= gpGlobals->maxEntities ) return NULL;
	edict_t *entity = ctx.pEngine->PEntityOfEntIndex( index );
	return entity != NULL && !entity->IsFree() && AgPB_RefEHandle( entity ) == handle ? entity : NULL;
}

void RefreshInstances( const BotEngineContext &ctx )
{
	if ( gpGlobals->curtime < nextRefresh ) return;
	nextRefresh = gpGlobals->curtime + 0.15f;
	instances.clear();
	switches.clear();
	passages.clear();
	floors.clear();
	teleports.clear();
	for ( int i = gpGlobals->maxClients + 1; i < gpGlobals->maxEntities; ++i )
	{
		edict_t *entity = ctx.pEngine->PEntityOfEntIndex( i );
		if ( entity == NULL || entity->IsFree() || entity->GetUnknown() == NULL ) continue;
		const char *name = entity->GetClassName();
		if ( !name || ( V_stricmp( name, "func_breakable" ) && V_stricmp( name, "func_button" ) &&
		     V_stricmp( name, "func_rot_button" ) && V_stricmp( name, "func_door" ) &&
		     V_stricmp( name, "func_physbox" ) && V_stricmp( name, "func_physbox_multiplayer" ) &&
		     V_stricmp( name, "func_door_rotating" ) && V_stricmp( name, "prop_door_rotating" ) &&
		     V_stricmp( name, "trigger_once" ) && V_stricmp( name, "trigger_multiple" ) &&
		     V_stricmp( name, "trigger_teleport" ) && V_stricmp( name, "func_brush" ) &&
		     ( mapIO.deliveries.empty() || V_strnicmp( name, "weapon_", 7 ) ) ) ) continue;
		const int source = MapEntity( ctx, entity );
		const uintp handle = AgPB_RefEHandle( entity );
		if ( !V_stricmp( name, "trigger_teleport" ) )
		{
			teleports.push_back( handle );
			ICollideable *shape = entity->GetCollideable();
			if ( shape && ( shape->GetSolidFlags() & FSOLID_TRIGGER ) ) activeSweeps.insert( handle );
		}
		if ( source < 0 ) continue;
		instances.push_back( { source, handle } );
		if ( mapIO.entities[source].advances ) switches.push_back( { source, handle } );
		if ( !mapIO.PassageControls( source ).empty() ) passages.push_back( { source, handle } );
		if ( !mapIO.SupportControls( source ).empty() ) floors.push_back( { source, handle } );
	}
	for ( auto it = retryAfter.begin(); it != retryAfter.end(); )
		if ( it->second <= gpGlobals->curtime ) it = retryAfter.erase( it );
		else ++it;
}
}

// A disabled trigger is absent from trigger enumeration. Its brush can
// still be clipped directly while humans wait for the map to enable it.
bool AgPB_InsideTeleport( const BotEngineContext &ctx, ICollideable *trigger, const Vector &from, const Vector &to )
{
	const Vector center( 0.0f, 0.0f, AgPB_HullDuckHeight() * 0.5f );
	Ray_t ray;
	ray.Init( from + center, to + center );
	trace_t hit;
	ctx.pTrace->ClipRayToCollideable( ray, MASK_ALL, trigger, &hit );
	return hit.allsolid;
}

ICollideable *AgPB_TeleportAt( const BotEngineContext &ctx, const Vector &point )
{
	if ( !gpGlobals || !ctx.pTrace || !ctx.pEngine ) return NULL;
	RefreshInstances( ctx );
	ICollideable *best = NULL;
	float area = FLT_MAX;
	for ( uintp handle : teleports )
	{
		edict_t *entity = LiveEntity( ctx, handle );
		if ( !entity ) continue;
		ICollideable *trigger = entity->GetCollideable();
		if ( trigger == NULL ) continue;
		const Vector size = trigger->OBBMaxs() - trigger->OBBMins();
		if ( size.x * size.y >= area ) continue;
		Vector local;
		VectorITransform( point + Vector( 0, 0, AgPB_HullDuckHeight() * 0.5f ),
		                  trigger->CollisionToWorldTransform(), local );
		if ( !local.WithinAABox( trigger->OBBMins(), trigger->OBBMaxs() ) ||
		     !AgPB_InsideTeleport( ctx, trigger, point, point ) ) continue;
		area = size.x * size.y;
		best = trigger;
	}
	return best;
}

const AgPBIO::Graph &AgPB_RouteIO() { return mapIO; }
bool AgPB_ButtonPressed( uintp handle ) { return pressedButtons.count( handle ) != 0; }

edict_t *AgPB_MapInstance( const BotEngineContext &ctx, int source )
{
	RefreshInstances( ctx );
	edict_t *result = NULL;
	for ( const Instance &live : instances )
	{
		if ( live.source != source ) continue;
		edict_t *entity = LiveEntity( ctx, live.handle );
		if ( !entity ) continue;
		if ( result ) return NULL; // Ambiguous template instances.
		result = entity;
	}
	return result;
}

bool AgPB_OutsideSweep( const BotEngineContext &ctx, uintp handle, const Vector &feet )
{
	edict_t *entity = LiveEntity( ctx, handle );
	ICollideable *shape = entity ? entity->GetCollideable() : NULL;
	if ( !shape || !ctx.pTrace ) return false;
	Ray_t ray;
	ray.Init( feet, feet, Vector( -20, -20, 1 ), Vector( 20, 20, AgPB_HullStandHeight() ) );
	trace_t hit;
	ctx.pTrace->ClipRayToCollideable( ray, MASK_ALL, shape, &hit );
	return !hit.DidHit();
}

// A shelter is a hole in a teleport brush, not a teleporter entrance.
// Clip the actual compound brush; its enclosing AABB contains both.
uintp AgPB_ShelterSweep( const BotEngineContext &ctx, const Vector &center, float radius )
{
	if ( radius <= 0 || !ctx.pTrace ) return (uintp)INVALID_EHANDLE_INDEX;
	RefreshInstances( ctx );
	for ( uintp handle : teleports )
	{
		edict_t *entity = LiveEntity( ctx, handle );
		ICollideable *shape = entity ? entity->GetCollideable() : NULL;
		if ( !shape || !AgPB_OutsideSweep( ctx, handle, center ) ) continue;
		Vector local;
		VectorITransform( center + Vector( 0, 0, 32 ), shape->CollisionToWorldTransform(), local );
		if ( !local.WithinAABox( shape->OBBMins(), shape->OBBMaxs() ) ) continue;
		for ( float span = radius * 2; span <= radius * 16; span *= 2 )
		{
			const Vector x( span, 0, 0 ), y( 0, span, 0 );
			const auto inside = [&]( const Vector &p ) { return AgPB_InsideTeleport( ctx, shape, p, p ); };
			if ( inside( center + x ) && inside( center - x ) && inside( center + y ) && inside( center - y ) )
				return handle;
		}
	}
	return (uintp)INVALID_EHANDLE_INDEX;
}

bool AgPB_SweepPassed( const BotEngineContext &ctx, uintp handle )
{
	edict_t *entity = LiveEntity( ctx, handle );
	ICollideable *shape = entity ? entity->GetCollideable() : NULL;
	if ( !shape ) return true;
	if ( shape->GetSolidFlags() & FSOLID_TRIGGER )
	{
		activeSweeps.insert( handle );
		return false;
	}
	return activeSweeps.count( handle ) != 0;
}

void AgPB_ResetRouteIO()
{
	instances.clear();
	switches.clear();
	passages.clear();
	floors.clear();
	teleports.clear();
	activeSweeps.clear();
	pressedButtons.clear();
	nextRefresh = 0;
	retryAfter.clear();
}

void AgPB_LoadRouteIO( IVEngineServer *server )
{
	AgPB_ResetRouteIO();
	mapIO = AgPBIO::Graph();
	const char *data = server != NULL ? server->GetMapEntitiesString() : NULL;
	char key[128], value[4096];
	while ( data != NULL && ( data = server->ParseFile( data, key, sizeof( key ) ) ) != NULL )
	{
		if ( V_strcmp( key, "{" ) != 0 ) break;
		mapIO.entities.emplace_back();
		while ( ( data = server->ParseFile( data, key, sizeof( key ) ) ) != NULL && V_strcmp( key, "}" ) != 0 )
		{
			data = server->ParseFile( data, value, sizeof( value ) );
			if ( data == NULL ) return;
			mapIO.entities.back().Read( key, value );
		}
	}
	mapIO.Build();
}

static bool ReadKeyFloat( const BotEngineContext &ctx, edict_t *entity, const char *key, float &value )
{
	CBaseEntity *base = static_cast<CBaseEntity *>( AgPB_EntityBase( entity ) );
	char text[64];
	if ( ctx.pServerTools == NULL || base == NULL ||
	     !ctx.pServerTools->GetKeyValue( base, key, text, sizeof( text ) ) )
		return false;
	value = V_atof( text );
	return IsFinite( value );
}

static bool ExplosionProperties( const BotEngineContext &ctx, edict_t *entity, float &radius )
{
	// CBreakableProp loads model prop_data into this runtime keyfield, so
	// zero map-level fields need not mean a prop is safe to break.
	float damage;
	if ( !ReadKeyFloat( ctx, entity, "ExplodeDamage", damage ) || damage <= 0.0f ) return false;
	float overrideRadius;
	if ( ReadKeyFloat( ctx, entity, "ExplodeRadius", overrideRadius ) )
		radius = AgPBPropAvoid::BreakExplosionRadius( damage, overrideRadius,
			AgPB_ReadNetVarFloat( entity, "m_flModelScale", 1.0f ) );
	return true;
}

static bool IsPhysicsProp( const char *name )
{
	return name != NULL && ( Q_stricmp( name, "prop_physics" ) == 0 ||
		Q_stricmp( name, "prop_physics_multiplayer" ) == 0 ||
		Q_stricmp( name, "prop_physics_override" ) == 0 );
}

static float DistanceSquaredToBounds( const Vector &point, const Vector &low, const Vector &high )
{
	Vector offset;
	for ( int i = 0; i < 3; ++i )
		offset[i] = point[i] - clamp( point[i], low[i], high[i] );
	return offset.LengthSqr();
}

static bool OutsideOwnBlast( const BotEngineContext &ctx, edict_t *self, const AgPBObstacle &target )
{
	if ( ctx.pPlayerInfoManager == NULL || !target.center.IsValid() ) return false;
	IPlayerInfo *shooter = ctx.pPlayerInfoManager->GetPlayerInfo( self );
	if ( shooter == NULL ) return false;
	const Vector origin = shooter->GetAbsOrigin();
	const Vector low = origin + shooter->GetPlayerMins(), high = origin + shooter->GetPlayerMaxs();
	return low.IsValid() && high.IsValid() &&
		AgPBPropAvoid::OutsideOwnBlast( DistanceSquaredToBounds( target.center, low, high ), target.blastRadius );
}

static void Classify( const BotEngineContext &ctx, AgPBObstacle &result, int durableBrushHealthLimit, edict_t *shooter )
{
	if ( result.entity == NULL || result.entity->IsFree() || result.entity->GetUnknown() == NULL )
	{
		result.kind = "world-or-static";
		return;
	}

	const char *name = result.entity->GetClassName();
	if ( name == NULL )
		name = "";

	// GetPlayerInfo assumes CBasePlayer internally: never call it for props.
	CGlobalVars *globals = gpGlobals;
	const int entry = NetVar_HandleEntry( result.handle );
	if ( Q_stricmp( name, "player" ) == 0 ||
	     ( globals != NULL && entry > 0 && entry <= globals->maxClients ) )
	{
		result.kind = "player";
		return;
	}

	if ( Q_strncmp( name, "func_door", 9 ) == 0 || Q_strncmp( name, "prop_door", 9 ) == 0 )
	{
		result.kind = "door";
		return;
	}

	result.healthKnown = ReadInt( result.entity, "m_iHealth", result.health );
	result.damageKnown = ReadInt( result.entity, "m_takedamage", result.damage );
	if ( !result.healthKnown )
		result.healthKnown = ReadKeyInt( ctx, result.entity, "health", result.health );
	const bool surface = Q_stricmp( name, "func_breakable_surf" ) == 0;
	const bool brush = Q_stricmp( name, "func_breakable" ) == 0 || surface;
	// CPhysBoxMultiplayer inherits CPhysBox's brush health and damage rules.
	const bool physicsBrush = Q_stricmp( name, "func_physbox" ) == 0 ||
	                          Q_stricmp( name, "func_physbox_multiplayer" ) == 0;
	const bool physics = IsPhysicsProp( name );
	result.kind = physics ? "physics-prop" : ( brush || physicsBrush ? "breakable-brush" : "entity" );

	// Source IsBreakableEntity's public / reflected checks. Its damage modifiers,
	// minimum damage, and non-network health / takedamage cannot be assumed.
	const bool groupAllowed = result.collisionGroup == COLLISION_GROUP_PUSHAWAY ||
	                          result.collisionGroup == COLLISION_GROUP_BREAKABLE_GLASS ||
	                          result.collisionGroup == COLLISION_GROUP_NONE;
	int broken = 0;
	result.broken = ReadInt( result.entity, "m_bIsBroken", broken ) && broken != 0;
	// CBreakableSurface::TraceAttack breaks an intact pane independently of
	// its health. Only m_bIsBroken confirms that surface is already shattered.
	if ( !surface && brush && result.healthKnown && result.health <= 0 )
		result.broken = true;
	int physicsMode = 0, minDamage = 0;
	const bool nonSolidPhysics = Q_stricmp( name, "prop_physics_multiplayer" ) == 0 &&
		ReadKeyInt( ctx, result.entity, "physicsmode", physicsMode ) && physicsMode != kSolidPhysicsMode;
	const bool largeDamageRequired = ReadKeyInt( ctx, result.entity, "minhealthdmg", minDamage ) && minDamage >= 50;
	bool canTakeDamage = !result.damageKnown || result.damage == DAMAGE_YES;
	if ( physicsBrush || ( brush && !surface ) )
	{
		int spawnFlags = 0;
		const bool known = ReadInt( result.entity, "m_spawnflags", spawnFlags ) ||
			ReadKeyInt( ctx, result.entity, "spawnflags", spawnFlags );
		canTakeDamage = canTakeDamage && ( known ? ( spawnFlags & kBreakTriggerOnly ) == 0 : result.damageKnown );
		const int source = MapEntity( ctx, result.entity );
		if ( source >= 0 )
		{
			const AgPBIO::Entity &rule = mapIO.entities[source];
			if ( rule.immune || ( !known && ( rule.flags & kBreakTriggerOnly ) ) ||
			     ( shooter && !rule.Allows( AgPB_ReadNetVarInt( shooter, "m_iTeamNum", -1 ) ) ) )
				canTakeDamage = false;
		}
	}
	// An intact physics object can have zero health. Require known positive health.
	const bool physicsBreakable = ( physics || physicsBrush ) &&
		AgPBPropAvoid::KnownBreakHealth( result.healthKnown, result.health );
	const bool admissible = ( brush || physicsBreakable ) && groupAllowed && !result.broken &&
		!nonSolidPhysics && !largeDamageRequired && canTakeDamage;
	const bool canClear = admissible &&
		( !result.healthKnown || ( ( surface || result.health > 0 ) && result.health <= 200 ) );
	if ( durableBrushHealthLimit && admissible && ( brush || ( physicsBrush && durableBrushHealthLimit == INT_MAX ) ) &&
	     !surface && result.healthKnown &&
	     result.health > 0 && result.health < durableBrushHealthLimit )
	{
		int explosion = 0;
		result.durableBrush = ReadKeyInt( ctx, result.entity, "explodemagnitude", explosion ) && explosion == 0;
	}
	const bool explosive = physics && canClear && ExplosionProperties( ctx, result.entity, result.blastRadius );
	result.breakableCandidate = canClear && !explosive;
	result.explosiveCandidate = explosive && result.blastRadius > 0.0f && IsFinite( result.blastRadius );
}

class CObstacleTraceFilter : public CTraceFilter
{
public:
	explicit CObstacleTraceFilter( IHandleEntity *ignore, bool forecast = false ) :
		m_Ignore( ignore ), m_Forecast( forecast ) {}
	bool ShouldHitEntity( IHandleEntity *entity, int )
	{
		if ( entity == m_Ignore ) return false;
		if ( !m_Forecast || !entity || !gpGlobals ) return true;
		// A moving teammate cannot predict a blind corner. Actual shots still trace players.
		const int index = NetVar_HandleEntry( NetVar_HandleValue( entity->GetRefEHandle() ) );
		return index <= 0 || index > gpGlobals->maxClients;
	}
private:
	IHandleEntity *m_Ignore;
	bool m_Forecast;
};

void AgPB_ClassifyObstacle( const BotEngineContext &ctx, edict_t *entity, AgPBObstacle &result,
                            int durableBrushHealthLimit, edict_t *shooter )
{
	result = AgPBObstacle();
	if ( entity == NULL || entity->IsFree() || ctx.pTrace == NULL ) return;
	IHandleEntity *handle = EntityHandle( entity );
	ICollideable *collide = handle != NULL ? ctx.pTrace->GetCollideable( handle ) : NULL;
	if ( collide == NULL ) return;
	result.found = true;
	result.entity = entity;
	result.handle = AgPB_RefEHandle( entity );
	result.collisionGroup = collide->GetCollisionGroup();
	VectorTransform( ( collide->OBBMins() + collide->OBBMaxs() ) * 0.5f,
	                 collide->CollisionToWorldTransform(), result.center );
	Classify( ctx, result, durableBrushHealthLimit, shooter );
}

static bool AimHitsEntity( const BotEngineContext &ctx, edict_t *self, edict_t *target, unsigned int mask,
                            const Vector &eye, const Vector &point, bool forecast )
{
	if ( ctx.pTrace == NULL || ctx.pGameEnts == NULL || target == NULL ) return false;
	Vector direction = point - eye;
	if ( VectorNormalize( direction ) < 0.01f ) return false;
	Ray_t ray;
	ray.Init( eye, point + direction * 8.0f );
	CObstacleTraceFilter filter( EntityHandle( self ), forecast );
	trace_t trace;
	ctx.pTrace->TraceRay( ray, mask, &filter, &trace );
	return !trace.startsolid && !trace.allsolid && trace.m_pEnt != NULL &&
		ctx.pGameEnts->BaseEntityToEdict( trace.m_pEnt ) == target;
}

bool AgPB_ObstacleAimClear( const BotEngineContext &ctx, edict_t *self, edict_t *target,
                            const Vector &eye, const Vector &point, bool forecast )
{
	return AimHitsEntity( ctx, self, target, MASK_SHOT, eye, point, forecast );
}

bool AgPB_UseAimClear( const BotEngineContext &ctx, edict_t *self, edict_t *target,
                        const Vector &eye, const Vector &point )
{
	// CBasePlayer::FindUseEntity includes clip brushes in its CS use trace.
	return AimHitsEntity( ctx, self, target, MASK_NPCSOLID_BRUSHONLY | MASK_OPAQUE_AND_NPCS, eye, point, false );
}

void AgPB_AttemptedControl( uintp handle, float delay )
{
	// Commands are attempts. Never infer a gate state or a counter value.
	retryAfter[handle] = gpGlobals->curtime + clamp( delay + 0.75f, 1.5f, 8.0f );
}

bool AgPB_TimedDoorTrigger( const BotEngineContext &ctx, edict_t *self, edict_t *door,
                            const Vector &point, uintp &trigger )
{
	trigger = (uintp)INVALID_EHANDLE_INDEX;
	if ( !door ) return false;
	const int source = mapIO.TimedDoorTrigger( MapEntity( ctx, door ), AgPB_ReadNetVarInt( self, "m_iTeamNum", -1 ) );
	if ( source < 0 ) return false;
	RefreshInstances( ctx );
	bool elsewhere = false;
	for ( const Instance &live : instances )
	{
		if ( live.source != source ) continue;
		edict_t *entity = LiveEntity( ctx, live.handle );
		ICollideable *shape = entity ? entity->GetCollideable() : NULL;
		if ( !shape ) continue;
		Ray_t ray;
		ray.Init( point, point, Vector( -16, -16, 1 ), Vector( 16, 16, AgPB_HullDuckHeight() ) );
		trace_t hit;
		ctx.pTrace->ClipRayToCollideable( ray, MASK_ALL, shape, &hit );
		if ( !hit.DidHit() ) { elsewhere = true; continue; }
		if ( shape->GetSolidFlags() & FSOLID_TRIGGER ) trigger = live.handle;
		return true;
	}
	// After the first touch the brush is removed. A live instance at a
	// different location, on the other hand, needs normal control routing.
	return !elsewhere;
}

void AgPB_RouteControls( const BotEngineContext &ctx, edict_t *self, const Vector &eye,
                         edict_t *gate, std::vector<AgPBRouteControl> &options, bool missingFloor )
{
	options.clear();
	if ( !gpGlobals || !ctx.pTrace || !ctx.pEngine || !ctx.pServerTools || !ctx.pGameEnts ||
	     mapIO.entities.empty() ) return;
	const int goal = gate ? MapEntity( ctx, gate ) : -1;
	const auto &links = missingFloor ? mapIO.SupportControls( goal ) : mapIO.PassageControls( goal );
	if ( gate && links.empty() ) return;
	RefreshInstances( ctx );
	const int team = AgPB_ReadNetVarInt( self, "m_iTeamNum", -1 );
	for ( const Instance &live : gate ? instances : switches )
	{
		const AgPBIO::Entity &rule = mapIO.entities[live.source];
		if ( !rule.Allows( team ) || retryAfter.count( live.handle ) ) continue;
		const AgPBIO::Control *link = NULL;
		if ( gate )
		{
			for ( const auto &control : links )
				if ( !control.conditional && control.source == live.source ) { link = &control; break; }
			if ( !link ) continue;
		}
		edict_t *entity = LiveEntity( ctx, live.handle );
		ICollideable *shape = entity ? entity->GetCollideable() : NULL;
		if ( !shape ) continue;
		const auto action = link ? link->action : AgPBIO::Action::Shoot;
		if ( action == AgPBIO::Action::Touch && rule.type.compare( 0, 8, "trigger_" ) == 0 &&
		     !( shape->GetSolidFlags() & FSOLID_TRIGGER ) ) continue;

		AgPBObstacle wall;
		Vector local, closest;
		VectorITransform( eye, shape->CollisionToWorldTransform(), local );
		CalcClosestPointOnAABB( shape->OBBMins(), shape->OBBMaxs(), local, closest );
		VectorTransform( closest, shape->CollisionToWorldTransform(), wall.aimPosition );
		const float distance = ( wall.aimPosition - eye ).Length();
		if ( !IsFinite( distance ) || ( !gate && distance > 2400.0f ) ) continue;
		if ( action == AgPBIO::Action::Shoot )
		{
			const Vector surface = wall.aimPosition;
			AgPB_ClassifyObstacle( ctx, entity, wall, INT_MAX, self );
			if ( !wall.durableBrush ) continue;
			wall.aimPosition = wall.center;
			wall.visible = AgPB_ObstacleAimClear( ctx, self, entity, eye, wall.center );
			if ( !wall.visible )
			{
				wall.aimPosition = surface;
				wall.visible = AgPB_ObstacleAimClear( ctx, self, entity, eye, surface );
			}
		}
		else
		{
			wall.entity = entity;
			wall.handle = live.handle;
			wall.found = true;
			VectorTransform( ( shape->OBBMins() + shape->OBBMaxs() ) * 0.5f,
			                 shape->CollisionToWorldTransform(), wall.center );
			wall.visible = action == AgPBIO::Action::Use &&
				AgPB_UseAimClear( ctx, self, entity, eye, wall.aimPosition );
		}
		wall.pathDistance = distance;
		options.push_back( { wall, action, link ? link->steps : 0, link ? link->delay : 0,
		                     link ? link->counter : -1, live.source } );
	}
}

edict_t *AgPB_StageGate( const BotEngineContext &ctx, int source, const std::vector<AgPBRouteSpan> &spans,
                          bool duck, AgPBRouteSpan &blocked )
{
	// Reuse the live instance snapshot from AgPB_RouteControls. A relay to
	// some other corridor alone is insufficient evidence to stop here.
	if ( spans.empty() ) return NULL;
	for ( const Instance &live : passages )
	{
		const auto &links = mapIO.PassageControls( live.source );
		bool opens = false;
		for ( const auto &link : links )
			if ( link.source == source && link.action == AgPBIO::Action::Shoot &&
			     link.counter < 0 && !link.conditional ) { opens = true; break; }
		if ( !opens ) continue;
		edict_t *gate = LiveEntity( ctx, live.handle );
		if ( !gate || !gate->GetCollideable() ) continue;
		const auto &rule = mapIO.entities[live.source];
		const bool portal = rule.type == "trigger_teleport";
		if ( portal && !rule.Allows( 3 ) ) continue;
		Vector lo, hi;
		gate->GetCollideable()->WorldSpaceSurroundingBounds( &lo, &hi );
		lo -= Vector( 16, 16, AgPB_HullStandHeight() );
		hi += Vector( 16, 16, 0 );
		for ( const auto &span : spans )
		{
			const Vector &a = span.from, &b = span.to;
			if ( MAX( a.x, b.x ) < lo.x || MIN( a.x, b.x ) > hi.x ||
			     MAX( a.y, b.y ) < lo.y || MIN( a.y, b.y ) > hi.y ||
			     MAX( a.z, b.z ) < lo.z || MIN( a.z, b.z ) > hi.z ) continue;
			if ( !AgPB_GateClosed( ctx, gate, span.from, span.to, duck ) ) continue;
			if ( portal && !AgPB_InsideTeleport( ctx, gate->GetCollideable(), span.to, span.to ) ) continue;
			blocked = span;
			return gate;
		}
	}
	return NULL;
}

bool AgPB_ObstacleMeleeClear( const BotEngineContext &ctx, edict_t *self, edict_t *target,
                            const Vector &eye, const Vector &point )
{
	if ( ctx.pTrace == NULL || ctx.pGameEnts == NULL || target == NULL ) return false;
	Vector direction = point - eye;
	if ( VectorNormalize( direction ) < 0.01f ) return false;
	Ray_t ray;
	// Use the SDK default 40-unit slash reach (cs_weapon_parse.cpp).
	// The engine still performs the actual knife trace and damage via CUserCmd.
	ray.Init( eye, eye + direction * 40.0f );
	CObstacleTraceFilter filter( EntityHandle( self ) );
	trace_t trace;
	ctx.pTrace->TraceRay( ray, MASK_SOLID, &filter, &trace );
	if ( trace.fraction >= 1.0f && !trace.startsolid && !trace.allsolid )
	{
		// Same fallback hull as CKnife::SwingOrStab, only after a clear ray.
		// First hit must still be the target, including for nearby players.
		ray.Init( eye, eye + direction * 40.0f, Vector( -16, -16, -18 ), Vector( 16, 16, 18 ) );
		ctx.pTrace->TraceRay( ray, MASK_SOLID, &filter, &trace );
	}
	return !trace.startsolid && !trace.allsolid && trace.m_pEnt != NULL &&
		ctx.pGameEnts->BaseEntityToEdict( trace.m_pEnt ) == target;
}

static bool SelectObstacleAimPoint( const BotEngineContext &ctx, edict_t *self,
                                    const Vector &eye, const Ray_t &ray,
                                    ICollideable *collide, AgPBObstacle &candidate )
{
	candidate.aimPosition = candidate.center;
	if ( AgPB_ObstacleAimClear( ctx, self, candidate.entity, eye, candidate.aimPosition ) )
		return true;

	candidate.aimPosition = candidate.hitPosition;
	if ( AgPB_ObstacleAimClear( ctx, self, candidate.entity, eye, candidate.aimPosition ) )
		return true;

	// A swept-hull endpos is its reference origin, not the contact point. Move
	// its center into the target's local bounds to find a nearby surface point.
	// OBB bounds only propose an aim point: the bullet trace must still hit the
	// actual entity first, including for non-box collision models.
	Vector localPoint, closestPoint;
	VectorITransform( candidate.hitPosition - ray.m_StartOffset,
	                  collide->CollisionToWorldTransform(), localPoint );
	CalcClosestPointOnAABB( collide->OBBMins(), collide->OBBMaxs(), localPoint, closestPoint );
	VectorTransform( closestPoint, collide->CollisionToWorldTransform(), candidate.aimPosition );
	return AgPB_ObstacleAimClear( ctx, self, candidate.entity, eye, candidate.aimPosition );
}

// EnumerateEntities uses the same solid-edict spatial partition as Source ZBot.
// Enumeration order is unspecified: clip each candidate and select the first
// actual intersection along the segment, rather than the first enumeration hit.
enum class ObstacleProbe { Solid, Breakable, Explosive };

class CObstacleEnumerator : public IEntityEnumerator
{
public:
	CObstacleEnumerator( const BotEngineContext &ctx, edict_t *self, const Vector &eye,
	                     const Ray_t &ray, AgPBObstacle &result, uintp onlyHandle, ObstacleProbe probe,
	                     int durableBrushHealthLimit )
		: m_Ctx( ctx ), m_Self( self ), m_Ignore( EntityHandle( self ) ), m_Eye( eye ),
		  m_Ray( ray ), m_Result( result ), m_Fraction( 1.0f ),
		  m_OnlyHandle( onlyHandle ), m_Probe( probe ), m_DurableBrushHealthLimit( durableBrushHealthLimit ) {}

	bool EnumEntity( IHandleEntity *entity )
	{
		if ( entity == NULL || entity == m_Ignore )
			return true;
		if ( NetVar_HandleIsValid( m_OnlyHandle ) && NetVar_HandleValue( entity->GetRefEHandle() ) != m_OnlyHandle )
			return true;
		ICollideable *collide = m_Ctx.pTrace->GetCollideable( entity );
		if ( collide == NULL || collide->GetSolid() == SOLID_NONE )
			return true;
		const int group = collide->GetCollisionGroup();
		// Keep pushaway props, which ZBot deliberately detects outside player
		// collision traces; omit pickups, debris, and non-solid trigger volumes.
		if ( group == COLLISION_GROUP_WEAPON || group == COLLISION_GROUP_DEBRIS ||
		     group == COLLISION_GROUP_DEBRIS_TRIGGER ||
		     ( group != COLLISION_GROUP_PUSHAWAY &&
		       ( collide->GetSolidFlags() & ( FSOLID_TRIGGER | FSOLID_NOT_SOLID ) ) != 0 ) )
			return true;

		trace_t trace;
		// Physics pushaway objects may be excluded by the player movement mask.
		// We inspect geometry here; the result is a candidate, not a damage verdict.
		m_Ctx.pTrace->ClipRayToCollideable( m_Ray, MASK_ALL, collide, &trace );
		if ( !trace.DidHit() )
			return true;
		const float fraction = trace.startsolid || trace.allsolid ? 0.0f : trace.fraction;
		if ( m_Result.found && fraction >= m_Fraction )
			return true;

		const uintp handle = NetVar_HandleValue( entity->GetRefEHandle() );
		const int entry = NetVar_HandleEntry( handle );
		edict_t *edict = NetVar_HandleIsValid( handle ) && entry > 0 && entry < MAX_EDICTS
			? m_Ctx.pEngine->PEntityOfEntIndex( entry ) : NULL;
		if ( edict == NULL || edict->IsFree() || AgPB_RefEHandle( edict ) != handle )
			return true;

		AgPBObstacle candidate;
		candidate.found = true;
		candidate.entity = edict;
		candidate.handle = handle;
		candidate.collisionGroup = collide->GetCollisionGroup();
		candidate.hitPosition = trace.endpos;
		VectorTransform( ( collide->OBBMins() + collide->OBBMaxs() ) * 0.5f,
		                 collide->CollisionToWorldTransform(), candidate.center );
		if ( m_Probe != ObstacleProbe::Solid )
		{
			// As in ZBot's CBotBreakableEnumerator, filter before accepting a
			// candidate. Also skip unsafe shots instead of losing later targets.
			Classify( m_Ctx, candidate, m_DurableBrushHealthLimit, m_Self );
			const bool explosive = m_Probe == ObstacleProbe::Explosive;
			const bool shootable = explosive ? candidate.explosiveCandidate :
				candidate.breakableCandidate || candidate.durableBrush;
			if ( !shootable ||
			     !SelectObstacleAimPoint( m_Ctx, m_Self, m_Eye, m_Ray, collide, candidate ) )
				return true;
			if ( explosive && !OutsideOwnBlast( m_Ctx, m_Self, candidate ) ) return true;
			candidate.visible = true;
		}
		m_Fraction = fraction;
		m_Result = candidate;
		return true;
	}

	float Fraction() const { return m_Fraction; }
private:
	const BotEngineContext &m_Ctx;
	edict_t *m_Self;
	IHandleEntity *m_Ignore;
	const Vector &m_Eye;
	const Ray_t &m_Ray;
	AgPBObstacle &m_Result;
	float m_Fraction;
	uintp m_OnlyHandle;
	ObstacleProbe m_Probe;
	int m_DurableBrushHealthLimit;
};

static bool ScanPath( const BotEngineContext &ctx, edict_t *self,
                      const Vector &origin, const Vector &eye,
                      const Vector *points, const int *ids, int count,
                      float distance, bool crouched, bool expanded,
                      AgPBObstacle &result, uintp onlyHandle, ObstacleProbe probe, int durableBrushHealthLimit = 0 )
{
	IHandleEntity *ignore = EntityHandle( self );
	Vector start = origin;
	float walked = 0.0f;
	const float height = crouched ? AgPB_HullDuckHeight() : AgPB_HullStandHeight();
	// ZBot also handles PushawayTouch while crouched or stuck. Approximate
	// that near contact through the public swept hull: include low props at
	// the feet, but keep the long lookahead above walkable step obstacles.
	const bool contact = probe == ObstacleProbe::Explosive || ( distance == kNearDistance && ( crouched || expanded ) );
	const float width = ( expanded || contact ) ? AgPB_HULL_RADIUS : 0.0f;
	const Vector mins( -width, -width, contact ? 0.1f : kProbeBottom );
	const Vector maxs( width, width, height - 1.0f );

	for ( int i = 0; i < count && walked < distance; ++i )
	{
		Vector delta = points[i] - start;
		const float length = delta.Length();
		if ( length < 0.01f )
		{
			start = points[i];
			continue;
		}
		const float segment = MIN( length, distance - walked );
		const Vector end = start + delta * ( segment / length );
		Ray_t ray;
		ray.Init( start, end, mins, maxs );
		CObstacleEnumerator enumerator( ctx, self, eye, ray, result, onlyHandle, probe, durableBrushHealthLimit );
		ctx.pTrace->EnumerateEntities( ray, false, &enumerator );

		float fraction = enumerator.Fraction();
		// Diagnostics report the first movement obstruction. Breakable selection
		// uses the verified bullet line instead: a sill below a visible window
		// must not replace that window with a world-hull hit.
		if ( probe == ObstacleProbe::Solid )
		{
			CTraceFilterWorldAndPropsOnly worldFilter;
			trace_t worldTrace;
			ctx.pTrace->TraceRay( ray, MASK_PLAYERSOLID, &worldFilter, &worldTrace );
			const float worldFraction = worldTrace.startsolid || worldTrace.allsolid ? 0.0f : worldTrace.fraction;
			if ( !NetVar_HandleIsValid( onlyHandle ) && worldTrace.DidHit() && ( !result.found || worldFraction < fraction ) )
			{
				result.found = true;
				result.entity = NULL;
				result.handle = (uintp)INVALID_EHANDLE_INDEX;
				result.hitPosition = worldTrace.endpos;
				result.center = worldTrace.endpos;
				result.collisionGroup = -1;
				fraction = worldFraction;
			}
		}

		if ( result.found )
		{
			result.pathDistance = walked + fraction * segment;
			result.waypoint = ids != NULL ? ids[i] : -1;
			result.nearProbe = distance == kNearDistance;
			result.expanded = expanded || contact;
			if ( probe == ObstacleProbe::Solid )
			{
				Classify( ctx, result, 0, self );

				Ray_t sight;
				sight.Init( eye, result.center );
				CObstacleTraceFilter sightFilter( ignore );
				trace_t sightTrace;
				ctx.pTrace->TraceRay( sight, MASK_SHOT, &sightFilter, &sightTrace );
				edict_t *hit = sightTrace.m_pEnt != NULL && ctx.pGameEnts != NULL
					? ctx.pGameEnts->BaseEntityToEdict( sightTrace.m_pEnt ) : NULL;
				result.visible = !sightTrace.startsolid && !sightTrace.allsolid &&
					( sightTrace.fraction >= 1.0f || ( result.entity != NULL && hit == result.entity ) );
			}
			return true;
		}
		walked += segment;
		start = end;
	}
	return false;
}

bool AgPB_FindPathObstacle( const BotEngineContext &ctx, edict_t *self,
                           const Vector &origin, const Vector &eye,
                           const Vector *points, const int *ids, int count,
                           bool crouched, bool stuck, AgPBObstacle &result, uintp onlyHandle )
{
	result = AgPBObstacle();
	if ( ctx.pTrace == NULL || ctx.pEngine == NULL || self == NULL ||
	     points == NULL || count <= 0 )
		return false;
	if ( ScanPath( ctx, self, origin, eye, points, ids, count,
	               kNearDistance, crouched, stuck, result, onlyHandle, ObstacleProbe::Solid ) )
		return true;
	return ScanPath( ctx, self, origin, eye, points, ids, count,
	                 kFarDistance, crouched, false, result, onlyHandle, ObstacleProbe::Solid );
}

bool AgPB_FindPathBreakable( const BotEngineContext &ctx, edict_t *self,
                            const Vector &origin, const Vector &eye,
                            const Vector *points, const int *ids, int count,
                            bool crouched, bool stuck, AgPBObstacle &result, int durableBrushHealthLimit )
{
	result = AgPBObstacle();
	if ( ctx.pTrace == NULL || ctx.pEngine == NULL || ctx.pGameEnts == NULL ||
	     self == NULL || points == NULL || count <= 0 )
		return false;
	const uintp anyHandle = (uintp)INVALID_EHANDLE_INDEX;
	if ( ScanPath( ctx, self, origin, eye, points, ids, count,
	               kNearDistance, crouched, stuck, result, anyHandle, ObstacleProbe::Breakable, durableBrushHealthLimit ) )
		return true;
	return ScanPath( ctx, self, origin, eye, points, ids, count,
	                 kFarDistance, crouched, false, result, anyHandle, ObstacleProbe::Breakable, durableBrushHealthLimit );
}

bool AgPB_FindPathExplosive( const BotEngineContext &ctx, edict_t *self,
                            const Vector &origin, const Vector &eye,
                            const Vector *points, const int *ids, int count,
                            bool crouched, AgPBObstacle &result, uintp onlyHandle )
{
	result = AgPBObstacle();
	if ( ctx.pTrace == NULL || ctx.pEngine == NULL || ctx.pGameEnts == NULL ||
	     self == NULL || points == NULL || count <= 0 ) return false;
	return ScanPath( ctx, self, origin, eye, points, ids, count, kExplosiveLookahead,
		crouched, true, result, onlyHandle, ObstacleProbe::Explosive );
}

// SyPB CheckTerrain uses full local collision probes and finite collision memory;
// CS-EBOT is the comparison for alternate side/back recovery. Source SDK
// StepMove supplies only the physical step/floor contract, not bot decisions.
bool AgPB_BlocksWalkHull( ICollideable *collide )
{
	if ( collide == NULL || collide->GetSolid() == SOLID_NONE || ( collide->GetSolidFlags() & FSOLID_NOT_SOLID ) != 0 )
		return false;
	// Source CGameRules / CCSGameRules::ShouldCollide, PLAYER_MOVEMENT.
	// Pushaway props have separate obstacle inspection.
	switch ( collide->GetCollisionGroup() )
	{
	case COLLISION_GROUP_DEBRIS:
	case COLLISION_GROUP_DEBRIS_TRIGGER:
	case COLLISION_GROUP_INTERACTIVE_DEBRIS:
	case COLLISION_GROUP_IN_VEHICLE:
	case COLLISION_GROUP_WEAPON:
	case COLLISION_GROUP_VEHICLE_CLIP:
	case COLLISION_GROUP_DOOR_BLOCKER:
	case COLLISION_GROUP_DISSOLVING:
	case COLLISION_GROUP_PUSHAWAY:
		return false;
	default:
		return true;
	}
}

static bool NavigationSolid( ICollideable *collide )
{
	if ( collide == NULL || collide->GetSolid() == SOLID_NONE ) return false;
	const int group = collide->GetCollisionGroup();
	if ( group != COLLISION_GROUP_PUSHAWAY &&
		( collide->GetSolidFlags() & ( FSOLID_TRIGGER | FSOLID_NOT_SOLID ) ) != 0 ) return false;
	switch ( group )
	{
	case COLLISION_GROUP_DEBRIS:
	case COLLISION_GROUP_DEBRIS_TRIGGER:
	case COLLISION_GROUP_INTERACTIVE_DEBRIS:
	case COLLISION_GROUP_IN_VEHICLE:
	case COLLISION_GROUP_WEAPON:
	case COLLISION_GROUP_VEHICLE_CLIP:
	case COLLISION_GROUP_DOOR_BLOCKER:
	case COLLISION_GROUP_DISSOLVING:
		return false;
	default:
		return true;
	}
}

static bool IsPhysicsClass( const char *name )
{
	return name != NULL && ( Q_stricmp( name, "prop_physics" ) == 0 ||
		Q_stricmp( name, "prop_physics_multiplayer" ) == 0 || Q_stricmp( name, "prop_physics_override" ) == 0 );
}

class CGroundSupportFilter : public CTraceFilter
{
public:
	explicit CGroundSupportFilter( const BotEngineContext &ctx ) : m_Ctx( ctx ) {}
	bool ShouldHitEntity( IHandleEntity *entity, int )
	{
		if ( entity == NULL ) return false;
		ICollideable *collide = m_Ctx.pTrace->GetCollideable( entity );
		if ( !AgPB_BlocksWalkHull( collide ) || ( collide->GetSolidFlags() & FSOLID_TRIGGER ) != 0 ) return false;

		const uintp handle = NetVar_HandleValue( entity->GetRefEHandle() );
		const int index = NetVar_HandleEntry( handle );
		if ( !NetVar_HandleIsValid( handle ) || index <= 0 || index >= MAX_EDICTS ||
		     ( gpGlobals != NULL && index <= gpGlobals->maxClients ) ) return false;
		edict_t *edict = m_Ctx.pEngine->PEntityOfEntIndex( index );
		if ( edict == NULL || edict->IsFree() || AgPB_RefEHandle( edict ) != handle ) return false;
		const char *name = edict->GetClassName();
		if ( name == NULL || Q_stricmp( name, "player" ) == 0 || IsPhysicsClass( name ) ) return false;

		// Brushes and fixed or map-controlled solids can support walking. A
		// loose prop can pass through this segment without restoring its floor.
		if ( collide->GetSolid() == SOLID_BSP ) return true;
		const int moveType = AgPB_ReadNetVarInt( edict, "movetype", -1 );
		return moveType == MOVETYPE_NONE || moveType == MOVETYPE_PUSH;
	}

private:
	const BotEngineContext &m_Ctx;
};

static bool ProbeSupport( const BotEngineContext &ctx, const Vector &from, const Vector &to, Vector *gap )
{
	const auto withinWorld = []( const Vector &position ) {
		return position.IsValid() && fabsf( position.x ) <= MAX_COORD_FLOAT &&
			fabsf( position.y ) <= MAX_COORD_FLOAT && fabsf( position.z ) <= MAX_COORD_FLOAT;
	};
	if ( ctx.pTrace == NULL || ctx.pEngine == NULL || !withinWorld( from ) || !withinWorld( to ) ) return false;

	// Sample at half a player radius. The narrow traces keep a missing deck
	// from picking up the banks or railings beside the authored walking line.
	const float spacing = AgPB_HULL_RADIUS * 0.5f;
	const Vector height( 0.0f, 0.0f, 18.1f );
	const Vector delta = to - from;
	const int steps = MAX( 1, (int)ceilf( delta.Length() / spacing ) );
	CGroundSupportFilter filter( ctx );
	for ( int i = 0; i <= steps; ++i )
	{
		const Vector position = from + delta * ( (float)i / steps );
		Ray_t ray;
		ray.Init( position + height, position - height );
		trace_t hit;
		ctx.pTrace->TraceRay( ray, MASK_PLAYERSOLID, &filter, &hit );
		if ( gap && !hit.DidHit() ) *gap = position;
		if ( hit.startsolid || hit.allsolid || !IsFinite( hit.fraction ) ||
		     hit.fraction < 0.0f || hit.fraction >= 1.0f ||
		     !IsFinite( hit.plane.normal.z ) || hit.plane.normal.z < 0.7f ) return false;
	}
	return true;
}

class CNavigationHullFilter : public CTraceFilter
{
public:
	CNavigationHullFilter( IEngineTrace *trace, IHandleEntity *self, IHandleEntity *exitContact, int skipClients )
		: m_Trace( trace ), m_Self( self ), m_ExitContact( exitContact ), m_SkipClients( skipClients ) {}
	bool ShouldHitEntity( IHandleEntity *entity, int )
	{
		if ( m_SkipClients > 0 && entity != NULL )
		{
			const uintp handle = NetVar_HandleValue( entity->GetRefEHandle() );
			const int index = NetVar_HandleEntry( handle );
			if ( NetVar_HandleIsValid( handle ) && index > 0 && index <= m_SkipClients ) return false;
		}
		return entity != m_Self && entity != m_ExitContact && NavigationSolid( m_Trace->GetCollideable( entity ) );
	}
private:
	IEngineTrace *m_Trace;
	IHandleEntity *m_Self;
	IHandleEntity *m_ExitContact;
	int m_SkipClients;
};

class CNavigationPropEnumerator : public IEntityEnumerator
{
public:
	CNavigationPropEnumerator( const BotEngineContext &ctx, IHandleEntity *self,
		const Ray_t &ray, trace_t &hit, IHandleEntity *exitContact, int skipClients )
		: m_Ctx( ctx ), m_Self( self ), m_Ray( ray ), m_Hit( hit ), m_ExitContact( exitContact ), m_SkipClients( skipClients ) {}
	bool EnumEntity( IHandleEntity *entity )
	{
		if ( entity == NULL || entity == m_Self || entity == m_ExitContact ) return true;
		ICollideable *collide = m_Ctx.pTrace->GetCollideable( entity );
		if ( !NavigationSolid( collide ) ) return true;
		const uintp handle = NetVar_HandleValue( entity->GetRefEHandle() );
		const int index = NetVar_HandleEntry( handle );
		edict_t *edict = NetVar_HandleIsValid( handle ) && index > 0 && index < MAX_EDICTS
			? m_Ctx.pEngine->PEntityOfEntIndex( index ) : NULL;
		if ( ( index > 0 && index <= m_SkipClients ) || edict == NULL || edict->IsFree() || AgPB_RefEHandle( edict ) != handle ||
			( collide->GetCollisionGroup() != COLLISION_GROUP_PUSHAWAY && !IsPhysicsClass( edict->GetClassName() ) ) ) return true;
		trace_t candidate;
		// Pushaway objects can affect the player while missing MASK_PLAYERSOLID.
		// Clip their real collision shape, never their visual/OBB bounding box.
		m_Ctx.pTrace->ClipRayToCollideable( m_Ray, MASK_ALL, collide, &candidate );
		if ( candidate.DidHit() && ( !m_Hit.DidHit() ||
			( !m_Hit.startsolid && !m_Hit.allsolid &&
			( candidate.startsolid || candidate.allsolid || candidate.fraction < m_Hit.fraction ) ) ) ) m_Hit = candidate;
		return true;
	}
private:
	const BotEngineContext &m_Ctx;
	IHandleEntity *m_Self;
	const Ray_t &m_Ray;
	trace_t &m_Hit;
	IHandleEntity *m_ExitContact;
	int m_SkipClients;
};

static void NavigationHullTrace( const BotEngineContext &ctx, IHandleEntity *self,
                                 const Vector &from, const Vector &to,
                                 const Vector &mins, const Vector &maxs, trace_t &hit, IHandleEntity *exitContact = NULL,
                                 int skipClients = 0 )
{
	Ray_t ray; ray.Init( from, to, mins, maxs );
	CNavigationHullFilter filter( ctx.pTrace, self, exitContact, skipClients );
	ctx.pTrace->TraceRay( ray, MASK_PLAYERSOLID, &filter, &hit );
	CNavigationPropEnumerator props( ctx, self, ray, hit, exitContact, skipClients );
	ctx.pTrace->EnumerateEntities( ray, false, &props );
}

static edict_t *NavigationHitEntity( const BotEngineContext &ctx, const trace_t &hit )
{
	return ctx.pGameEnts != NULL && hit.m_pEnt != NULL ? ctx.pGameEnts->BaseEntityToEdict( hit.m_pEnt ) : NULL;
}

edict_t *AgPB_BlockedGate( const BotEngineContext &ctx, edict_t *self, const Vector &from,
                           const Vector *points, int count, bool duck, Vector &blockedFrom, Vector &blockedTo,
                           float &gateDistance, bool fullLink )
{
	if ( !gpGlobals || !ctx.pTrace || !ctx.pGameEnts || !points || mapIO.entities.empty() ) return NULL;
	const Vector mins( -16, -16, kProbeBottom ), maxs( 16, 16, duck ? AgPB_HullDuckHeight() : AgPB_HullStandHeight() );
	Vector start = from;
	// A failed support check identifies a specific edge. Probe its full
	// length once. Ordinary look-ahead stays bounded on every scan.
	const float limit = fullLink && count == 1 ? ( points[0] - from ).Length() : kFarDistance;
	float left = limit;
	for ( int i = 0; i < count && left > 0; ++i )
	{
		const Vector delta = points[i] - start;
		const float length = delta.Length();
		if ( length < 0.1f ) continue;
		const Vector end = start + delta * MIN( 1.0f, left / length );
		trace_t hit;
		NavigationHullTrace( ctx, EntityHandle( self ), start, end, mins, maxs, hit, NULL, gpGlobals->maxClients );
		if ( hit.DidHit() )
		{
			edict_t *entity = NavigationHitEntity( ctx, hit );
			if ( !entity || entity->IsFree() || mapIO.PassageControls( MapEntity( ctx, entity ) ).empty() ) return NULL;
			AgPBObstacle obstacle;
			AgPB_ClassifyObstacle( ctx, entity, obstacle, INT_MAX, self );
			blockedFrom = start;
			blockedTo = end;
			// Directly destructible gates belong to the normal path probe.
			if ( obstacle.breakableCandidate || obstacle.durableBrush ) return NULL;
			gateDistance = limit - left + hit.fraction * MIN( length, left );
			return entity;
		}
		left -= length;
		start = end;
	}
	return NULL;
}

bool AgPB_HasGroundSupport( const BotEngineContext &ctx, const Vector &from, const Vector &to )
{
	return ProbeSupport( ctx, from, to, NULL );
}

edict_t *AgPB_MissingFloor( const BotEngineContext &ctx, const Vector &from, const Vector &to )
{
	if ( !gpGlobals || !ctx.pEngine || !ctx.pTrace ) return NULL;
	RefreshInstances( ctx );
	if ( floors.empty() ) return NULL;
	Vector gap;
	gap.Invalidate();
	if ( ProbeSupport( ctx, from, to, &gap ) || !gap.IsValid() ) return NULL;

	// Disabled brushes are absent from the walk trace. Clip only those
	// with an Enable chain, at the unsupported sample, never across a jump.
	const Vector height( 0, 0, 18.1f );
	Ray_t ray;
	ray.Init( gap + height, gap - height );
	for ( const Instance &live : floors )
	{
		edict_t *floor = LiveEntity( ctx, live.handle );
		ICollideable *shape = floor ? floor->GetCollideable() : NULL;
		if ( !shape || !( shape->GetSolidFlags() & FSOLID_NOT_SOLID ) ) continue;
		trace_t hit;
		ctx.pTrace->ClipRayToCollideable( ray, MASK_PLAYERSOLID, shape, &hit );
		if ( hit.DidHit() && !hit.startsolid && !hit.allsolid && hit.plane.normal.z >= 0.7f ) return floor;
	}
	return NULL;
}

bool AgPB_GateClosed( const BotEngineContext &ctx, edict_t *gate, const Vector &from,
                       const Vector &to, bool duck, bool missingFloor )
{
	if ( !gate || gate->IsFree() || !gate->GetCollideable() || !ctx.pTrace ) return false;
	ICollideable *shape = gate->GetCollideable();
	if ( missingFloor ) return ( shape->GetSolidFlags() & FSOLID_NOT_SOLID ) != 0;
	if ( gate->GetClassName() && !V_stricmp( gate->GetClassName(), "trigger_teleport" ) )
		return !( shape->GetSolidFlags() & FSOLID_TRIGGER );
	if ( !AgPB_BlocksWalkHull( shape ) ) return false;
	Ray_t ray;
	ray.Init( from, to, Vector( -16, -16, kProbeBottom ),
	          Vector( 16, 16, duck ? AgPB_HullDuckHeight() : AgPB_HullStandHeight() ) );
	trace_t hit;
	ctx.pTrace->ClipRayToCollideable( ray, MASK_PLAYERSOLID, shape, &hit );
	return hit.DidHit();
}

uintp AgPB_RouteDoor( const BotEngineContext &ctx, edict_t *self,
	const Vector &from, const Vector &to, const Vector &mins, const Vector &maxs, bool waterExit, float &distance )
{
	const uintp noDoor = (uintp)INVALID_EHANDLE_INDEX;
	IHandleEntity *player = EntityHandle( self );
	if ( ctx.pTrace == NULL || player == NULL || !from.IsValid() || !to.IsValid() ||
	     !mins.IsValid() || !maxs.IsValid() || from == to ) return noDoor;

	CNavigationHullFilter filter( ctx.pTrace, player, NULL, gpGlobals != NULL ? gpGlobals->maxClients : 0 );
	const auto traceDoor = [&]( const Ray_t &ray ) {
		trace_t hit;
		ctx.pTrace->TraceRay( ray, MASK_PLAYERSOLID, &filter, &hit );
		edict_t *door = hit.DidHit() ? NavigationHitEntity( ctx, hit ) : NULL;
		const char *name = door != NULL && !door->IsFree() ? door->GetClassName() : NULL;
		if ( name == NULL || Q_strncmp( name, "func_door", 9 ) != 0 ) return noDoor;
		distance = hit.startsolid || hit.allsolid ? 0.0f : ray.m_Delta.Length() * hit.fraction;
		return IsFinite( distance ) && distance >= 0.0f ? AgPB_RefEHandle( door ) : noDoor;
	};
	Ray_t ray;
	const Vector lift( 0, 0, 0.1f );
	ray.Init( from + lift, to + lift, mins, maxs );
	const uintp door = traceDoor( ray );
	if ( NetVar_HandleIsValid( door ) || !waterExit ) return door;

	// At the waterline the swept feet may meet the lip first. Use EBot's
	// centered waypoint ray to identify a door closing the passage above it.
	const Vector center = ( mins + maxs ) * 0.5f;
	ray.Init( from + center, to + center );
	return traceDoor( ray );
}

static bool NavigationFloor( const BotEngineContext &ctx, const trace_t &hit )
{
	if ( hit.startsolid || hit.allsolid || hit.fraction >= 1.0f || hit.plane.normal.z < 0.7f ) return false;
	edict_t *entity = NavigationHitEntity( ctx, hit );
	if ( entity == NULL ) return true; // World/static-prop collision.
	if ( entity->IsFree() ) return false;
	const char *name = entity->GetClassName();
	return name != NULL && Q_stricmp( name, "player" ) != 0 && !IsPhysicsClass( name ) &&
		Q_strncmp( name, "func_door", 9 ) != 0 && Q_strncmp( name, "prop_door", 9 ) != 0;
}

bool AgPB_FindGroundProp( const BotEngineContext &ctx, edict_t *self,
                          const Vector &from, const Vector &to, bool crouched,
                          AgPBObstacle &result )
{
	result = AgPBObstacle();
	if ( ctx.pTrace == NULL || ctx.pEngine == NULL || ctx.pGameEnts == NULL ||
		!from.IsValid() || !to.IsValid() || EntityHandle( self ) == NULL ) return false;
	const Vector mins( -AgPB_HULL_RADIUS, -AgPB_HULL_RADIUS, 0 );
	const Vector maxs( AgPB_HULL_RADIUS, AgPB_HULL_RADIUS,
		crouched ? AgPB_HullDuckHeight() : AgPB_HullStandHeight() );
	trace_t hit;
	NavigationHullTrace( ctx, EntityHandle( self ), from + Vector( 0, 0, 0.1f ),
		to + Vector( 0, 0, 0.1f ), mins, maxs, hit );
	if ( !hit.DidHit() ) return false;
	AgPB_ClassifyObstacle( ctx, NavigationHitEntity( ctx, hit ), result );
	if ( !result.found ) { result.found = true; result.kind = "world-or-static"; }
	result.hitPosition = hit.endpos;
	result.pathDistance = ( to - from ).Length2D() * ( hit.startsolid || hit.allsolid ? 0.0f : hit.fraction );
	result.nearProbe = true; result.expanded = true;
	return Q_stricmp( result.kind, "physics-prop" ) == 0;
}

// Pushaway forces can leave a shallow current player/prop overlap. VPhysics
// does not supply fractionleftsolid, so prove exit using its real collision
// shape from the clear end back toward the overlapping start. This exception
// never crosses ordinary solid props and never certifies a raised step path.
static IHandleEntity *NavigationExitContact( const BotEngineContext &ctx, edict_t *contact,
                                             const Vector &from, const Vector &to,
                                             const Vector &mins, const Vector &maxs )
{
	IHandleEntity *handle = EntityHandle( contact );
	ICollideable *collide = handle != NULL ? ctx.pTrace->GetCollideable( handle ) : NULL;
	if ( !NavigationSolid( collide ) || collide->GetCollisionGroup() != COLLISION_GROUP_PUSHAWAY ||
		!IsPhysicsClass( contact->GetClassName() ) ) return NULL;
	const Vector delta = to - from;
	const float distance = delta.Length2D();
	if ( distance < 0.1f || fabsf( delta.z ) > 0.1f ) return NULL;
	Vector center;
	VectorTransform( ( collide->OBBMins() + collide->OBBMaxs() ) * 0.5f,
		collide->CollisionToWorldTransform(), center );
	const Vector away( from.x - center.x, from.y - center.y, 0 );
	if ( DotProduct( delta, away ) < 0 ||
		( away + delta ).Length2DSqr() <= away.Length2DSqr() + 0.01f ) return NULL;
	const Vector begin = from + Vector( 0, 0, 0.1f ), end = to + Vector( 0, 0, 0.1f );
	Ray_t ray; trace_t hit;
	ray.Init( begin, begin, mins, maxs );
	ctx.pTrace->ClipRayToCollideable( ray, MASK_ALL, collide, &hit );
	if ( !hit.startsolid && !hit.allsolid ) return NULL;
	ray.Init( end, end, mins, maxs );
	ctx.pTrace->ClipRayToCollideable( ray, MASK_ALL, collide, &hit );
	if ( hit.DidHit() ) return NULL;
	ray.Init( end, begin, mins, maxs );
	ctx.pTrace->ClipRayToCollideable( ray, MASK_ALL, collide, &hit );
	if ( !hit.DidHit() || hit.startsolid || hit.allsolid || !IsFinite( hit.fraction ) ||
		hit.fraction <= 0 || hit.fraction >= 1 ) return NULL;
	const float exitFraction = 1.0f - hit.fraction;
	if ( exitFraction * distance > AgPB_HULL_RADIUS ) return NULL;
	const float afterExit = MIN( 1.0f, exitFraction + 0.1f / distance );
	ray.Init( begin + delta * afterExit, end, mins, maxs );
	ctx.pTrace->ClipRayToCollideable( ray, MASK_ALL, collide, &hit );
	return hit.DidHit() ? NULL : handle;
}

// A floor witness from this inset box remains within the full player hull
// throughout an adjacent <=8-unit slice (8 inset +8 travel <=16 full radius).
// Full-width endpoint floor probes alone can bridge disjoint tiny supports.
static bool NavigationSupport( const BotEngineContext &ctx, IHandleEntity *self,
                                IHandleEntity *exitContact, const Vector &position, float stepSize, int skipClients )
{
	const float inset = AgPB_HULL_RADIUS * 0.5f;
	const Vector mins( -inset, -inset, 0 ), maxs( inset, inset, 1 );
	trace_t hit;
	NavigationHullTrace( ctx, self, position, position - Vector( 0, 0, stepSize + 0.2f ),
		mins, maxs, hit, exitContact, skipClients );
	return NavigationFloor( ctx, hit ) && position.z - hit.endpos.z <= stepSize + 0.1f;
}

static constexpr float NavigationGroundSegment = 128.0f;

static bool CanTraverseGround( const BotEngineContext &ctx, edict_t *self,
                               const Vector &from, const Vector &to, bool crouched, float stepSize,
                               edict_t *exitContact, int skipClients, float *floorHeight )
{
	IHandleEntity *handle = EntityHandle( self );
	if ( ctx.pTrace == NULL || ctx.pEngine == NULL || ctx.pGameEnts == NULL || handle == NULL ||
		!from.IsValid() || !to.IsValid() || !IsFinite( stepSize ) || stepSize <= 0.0f ||
		( to - from ).Length2D() > NavigationGroundSegment ) return false;
	const float epsilon = 0.1f;
	const Vector mins( -AgPB_HULL_RADIUS, -AgPB_HULL_RADIUS, 0 );
	const Vector maxs( AgPB_HULL_RADIUS, AgPB_HULL_RADIUS,
		crouched ? AgPB_HullDuckHeight() : AgPB_HullStandHeight() );
	IHandleEntity *exitHandle = NavigationExitContact( ctx, exitContact, from, to, mins, maxs );
	Vector current = from + Vector( 0, 0, epsilon );
	trace_t hit;
	NavigationHullTrace( ctx, handle, current, from - Vector( 0, 0, stepSize ), mins, maxs, hit, exitHandle, skipClients );
	if ( !NavigationFloor( ctx, hit ) ) return false;
	current = hit.endpos + Vector( 0, 0, epsilon );
	if ( exitHandle != NULL && fabsf( current.z - epsilon - from.z ) > 0.5f ) return false;
	if ( !NavigationSupport( ctx, handle, exitHandle, current, stepSize, skipClients ) ) return false;
	const Vector delta = to - from;
	const int steps = MAX( 1, (int)ceilf( delta.Length2D() / ( AgPB_HULL_RADIUS * 0.5f ) ) );
	for ( int i = 1; i <= steps; ++i )
	{
		Vector next = from + delta * ( (float)i / steps ); next.z = current.z;
		NavigationHullTrace( ctx, handle, current, next, mins, maxs, hit, exitHandle, skipClients );
		if ( hit.startsolid || hit.allsolid ) return false;
		if ( hit.fraction < 1.0f )
		{
			if ( exitHandle != NULL ) return false; // The exit proof covers flat separation only.
			NavigationHullTrace( ctx, handle, current, current + Vector( 0, 0, stepSize ), mins, maxs, hit, exitHandle, skipClients );
			if ( hit.startsolid || hit.allsolid ) return false;
			const Vector raised = hit.endpos; next.z = raised.z;
			NavigationHullTrace( ctx, handle, raised, next, mins, maxs, hit, exitHandle, skipClients );
			if ( hit.startsolid || hit.allsolid || hit.fraction < 1.0f ) return false;
		}
		NavigationHullTrace( ctx, handle, next, next - Vector( 0, 0, stepSize + 2 * epsilon ), mins, maxs, hit, exitHandle, skipClients );
		if ( !NavigationFloor( ctx, hit ) || fabsf( hit.endpos.z + epsilon - current.z ) > stepSize + epsilon ) return false;
		current = hit.endpos + Vector( 0, 0, epsilon );
		if ( exitHandle != NULL && fabsf( current.z - epsilon - from.z ) > 0.5f ) return false;
		if ( !NavigationSupport( ctx, handle, exitHandle, current, stepSize, skipClients ) ) return false;
	}
	if ( floorHeight != NULL ) *floorHeight = current.z - epsilon;
	return true;
}

bool AgPB_CanTraverseGround( const BotEngineContext &ctx, edict_t *self,
                             const Vector &from, const Vector &to, bool crouched, float stepSize, edict_t *exitContact )
{
	return CanTraverseGround( ctx, self, from, to, crouched, stepSize, exitContact, 0, NULL );
}

bool AgPB_CanTraverseWaitingGround( const BotEngineContext &ctx, edict_t *self,
                                    const Vector &from, const Vector &to, bool crouched, float stepSize )
{
	if ( gpGlobals == NULL || !from.IsValid() || !to.IsValid() ) return false;
	const Vector delta = to - from;
	const int parts = (int)( delta.Length2D() / NavigationGroundSegment ) + 1;
	Vector current = from;
	for ( int part = 1; part <= parts; ++part )
	{
		Vector next = from + delta * ( (float)part / parts );
		if ( !CanTraverseGround( ctx, self, current, next, crouched, stepSize, NULL, gpGlobals->maxClients, &next.z ) )
			return false;
		current = next;
	}
	return fabsf( current.z - to.z ) < AgPBTerminal::AnchorTolerance;
}
