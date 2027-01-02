// AgPB ZE combat. MITNC-1.0-only.
// ZE movement and melee follow CS-EBOT source/combat.cpp. Human aiming and
// firing retain SyPB GetAimPosition, FocusEnemy and FireWeapon. Source SDK
// interfaces provide direct visibility, weapon and damage checks.
//
// Copyright (c) 2003-2023, by HsK-Dev Blog.
// Copyright (c) 2003-2009, by Yet Another POD-Bot Development Team.
// Permission is hereby granted, free of charge, to any person obtaining a
// copy of this software and associated documentation files (the "Software"),
// to deal in the Software without restriction, including without limitation
// the rights to use, copy, modify, merge, publish, distribute, sublicense,
// and/or sell copies of the Software, and to permit persons to whom the
// Software is furnished to do so, subject to the following conditions:
// The above copyright notice and this permission notice shall be included
// in all copies or substantial portions of the Software.
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
// THE SOFTWARE.

#include <tier1/strtools.h>
#include <mathlib/mathlib.h>
#include <in_buttons.h>
#include <const.h>
#include <gametrace.h>
#include <iservernetworkable.h>
#include <iserverunknown.h>
#include <cmath>
#include <worldsize.h>
#include <vstdlib/random.h>
#include <filesystem.h>
#include <tier1/KeyValues.h>
#include <mathlib/IceKey.H>
#include "plugin.h"
#include "bot.h"
#include "game_mode.h"
#include "obstacle.h"
#include "combat_skill.h"
#include "combat_visibility.h"
#include "bullet_penetration.h"
#include "ze_melee.h"

extern CGlobalVars *gpGlobals;
extern bool AgPB_IsRoundFrozen();
extern IFileSystem *filesystem;
extern unsigned int AgPB_MapSerial();

ConVar agpb_combat( "agpb_combat", "1", FCVAR_GAMEDLL,
    "Enable local ZE weapon combat; 0 leaves navigation running." );
ConVar agpb_difficulty( "agpb_difficulty", "3", FCVAR_GAMEDLL,
    "SyPB creation difficulty: -1=skill1-100, 0=1-29, 1=30-49, 2=50-79, 3=80-99, 4=100." );
static ConVar agpb_combat_debug( "agpb_combat_debug", "0", FCVAR_GAMEDLL,
    "Log blocked ZE shots." );

namespace {
bool ReadVector( edict_t *entity, const char *name, Vector &value )
{
    const BotNetVar *field = AgPB_FindEntityNetVar( entity, name );
    if ( field != NULL && field->type == DPT_Vector )
    {
        value = AgPB_ReadNetVarVector( entity, name );
        if ( value.IsValid() ) return true;
    }
    // Local Source player data can send punch/view vectors as three float
    // elements. Missing reflection must not silently become zero recoil.
    for ( int i = 0; i < 3; ++i )
    {
        char element[96]; V_snprintf( element, sizeof( element ), "%s[%d]", name, i );
        field = AgPB_FindEntityNetVar( entity, element );
        if ( field == NULL || field->type != DPT_Float ) return false;
        value[i] = AgPB_ReadNetVarFloat( entity, element );
    }
    return value.IsValid();
}

bool ViewOffset( edict_t *entity, Vector &offset )
{
    return ReadVector( entity, "m_vecViewOffset", offset ) && offset.z > 0.0f;
}

bool InsideViewCone( const CAgPB &bot, const Vector &eye, const Vector &point )
{
    Vector direction = point - eye, forward;
    if ( VectorNormalize( direction ) < 0.01f ) return false;
    AngleVectors( QAngle( bot.GetNetVarFloat( "m_angEyeAngles[0]" ), bot.GetNetVarFloat( "m_angEyeAngles[1]" ), 0 ), &forward );
    const int reflected = bot.GetNetVarInt( "m_iFOV", 0 );
    const float fov = reflected > 0 && reflected < 180 ? float( reflected ) : 90.0f;
    return DotProduct( forward, direction ) >= cosf( DEG2RAD( fov * 0.5f ) );
}

bool NamedWeapon( edict_t *weapon, const char *name )
{
    const char *actual = weapon != NULL ? weapon->GetClassName() : NULL;
    return actual != NULL && Q_stricmp( actual, name ) == 0;
}

bool SniperWeapon( edict_t *weapon )
{
    return NamedWeapon( weapon, "weapon_awp" ) || NamedWeapon( weapon, "weapon_scout" ) ||
        NamedWeapon( weapon, "weapon_g3sg1" ) || NamedWeapon( weapon, "weapon_sg550" );
}

edict_t *OwnedActiveWeapon( const CAgPB &bot, uintp &handle )
{
    handle = (uintp)INVALID_EHANDLE_INDEX;
    if ( !bot.GetNetVarHandleValue( "m_hActiveWeapon", &handle ) ) return NULL;
    edict_t *weapon = bot.HandleToEdict( handle );
    if ( weapon == NULL ) return NULL;
    const BotNetVar *owner = AgPB_FindEntityNetVar( weapon, "m_hOwner" );
    void *base = AgPB_EntityBase( weapon );
    return owner != NULL && owner->type == DPT_Int && base != NULL &&
        NetVar_GetHandle( base, *owner ) == AgPB_RefEHandle( bot.Edict() ) ? weapon : NULL;
}

bool ReadFloat( edict_t *entity, const char *name, float &value )
{
    const BotNetVar *field = AgPB_FindEntityNetVar( entity, name );
    if ( field == NULL || field->type != DPT_Float ) return false;
    value = AgPB_ReadNetVarFloat( entity, name );
    return std::isfinite( value );
}

struct WeaponZoom {
    AgPBFiring::Zoom level = AgPBFiring::Zoom::Unknown;
    bool resuming = false;
    bool settling = false;
};

WeaponZoom ReadWeaponZoom( const CAgPB &bot, AgPBFiring::Weapon weapon, float now )
{
    using namespace AgPBFiring;
    WeaponZoom zoom;
    if ( !SupportsZoom( weapon ) || bot.GetNetVarInt( "m_bHasShield", 0 ) != 0 ) return zoom;
    zoom.level = ZoomForFov( weapon, bot.GetNetVarInt( "m_iFOV", -1 ), bot.GetNetVarInt( "m_iDefaultFOV", 90 ) );
    if ( zoom.level == Zoom::Unknown ) return zoom;
    // Native sniper reload and bolt cycling may temporarily show default FOV.
    zoom.resuming = zoom.level == Zoom::Unzoomed && ScopedSniper( weapon ) &&
        bot.GetNetVarInt( "m_bResumeZoom", 0 ) != 0;
    float changedAt, rate;
    if ( ReadFloat( bot.Edict(), "m_flFOVTime", changedAt ) &&
         ReadFloat( bot.Edict(), "m_flFOVRate", rate ) && rate > 0.0f )
    {
        // CSBaseGun uses a 0.05s rate for automatic rescope. Manual sniper
        // zoom accuracy takes longer than the visual interpolation.
        if ( IsZoomed( zoom.level ) && ScopedSniper( weapon ) && rate > 0.05f )
            rate = MAX( rate, BoltSniper( weapon ) ? 0.15f : 0.30f );
        zoom.settling = now < changedAt + rate;
    }
    return zoom;
}

bool SecondaryAttackReady( edict_t *weapon, float now )
{
    float secondaryAttack;
    return ReadFloat( weapon, "m_flNextSecondaryAttack", secondaryAttack ) && now >= secondaryAttack;
}

bool BurstSwitchReady( const CAgPB &bot, edict_t *weapon, const AgPBFiring::Input &fire, float playerAttack )
{
    if ( !AgPBFiring::SupportsBurstMode( fire.weapon ) || fire.now < playerAttack ||
         bot.GetNetVarInt( "m_bHasShield", 0 ) != 0 )
        return false;

    const int burst = AgPB_ReadNetVarInt( weapon, "m_bBurstMode", -1 );
    if ( ( burst != 0 && burst != 1 ) || !AgPBFiring::ToggleBurstMode( fire.weapon, fire.distance, burst == 1 ) ||
         AgPB_ReadNetVarInt( weapon, "m_iBurstShotsRemaining", -1 ) != 0 )
        return false;

    return SecondaryAttackReady( weapon, fire.now );
}

int WeaponClip( edict_t *weapon )
{
    const BotNetVar *field = AgPB_FindEntityNetVar( weapon, "m_iClip1" );
    // The SDK's SendPropIntWithMinusOneFlag proxy sends stored clip + 1.
    return field != NULL && field->type == DPT_Int
        ? AgPB_ReadNetVarInt( weapon, "m_iClip1" ) - 1 : -1;
}

static const unsigned int BulletTraceMask = MASK_SOLID | CONTENTS_DEBRIS | CONTENTS_HITBOX;

class CombatTraceFilter : public CTraceFilter
{
public:
    explicit CombatTraceFilter( IHandleEntity *self, edict_t *onlyPlayer = NULL ) :
        m_Self( self ), m_Target( onlyPlayer != NULL ? AgPB_RefEHandle( onlyPlayer ) : (uintp)INVALID_EHANDLE_INDEX ) {}
    bool ShouldHitEntity( IHandleEntity *entity, int ) override
    {
        if ( entity == NULL || entity == m_Self ) return false;
        if ( !NetVar_HandleIsValid( m_Target ) || gpGlobals == NULL ) return true;
        // ZE humans can share the same space. Keep the target and every map obstacle.
        const uintp handle = NetVar_HandleValue( entity->GetRefEHandle() );
        const int index = NetVar_HandleEntry( handle );
        return handle == m_Target || !NetVar_HandleIsValid( handle ) || index < 1 || index > gpGlobals->maxClients;
    }
private:
    IHandleEntity *m_Self;
    uintp m_Target;
};

bool FirstHit( const BotEngineContext &ctx, edict_t *self, edict_t *target,
               const Vector &eye, const Vector &end, bool zeHuman = false )
{
    if ( ctx.pTrace == NULL || ctx.pGameEnts == NULL || self == NULL ||
         self->IsFree() || self->GetUnknown() == NULL || target == NULL ||
         !eye.IsValid() || !end.IsValid() ) return false;
    IServerNetworkable *network = self->GetNetworkable();
    if ( network == NULL || network->GetEntityHandle() == NULL ) return false;
    CombatTraceFilter filter( network->GetEntityHandle(), zeHuman ? target : NULL );
    Ray_t ray; ray.Init( eye, end );
    trace_t hit;
    ctx.pTrace->TraceRay( ray, zeHuman ? BulletTraceMask : MASK_SHOT, &filter, &hit );
    return !hit.startsolid && !hit.allsolid && hit.m_pEnt != NULL &&
        ctx.pGameEnts->BaseEntityToEdict( hit.m_pEnt ) == target;
}

bool VisibleSpot( const BotEngineContext &ctx, edict_t *self, edict_t *target,
                  const Vector &eye, const Vector &point, bool zeHuman = false )
{
    Vector direction = point - eye;
    return point.IsValid() && VectorNormalize( direction ) >= 0.01f &&
        FirstHit( ctx, self, target, eye, point + direction * 8.0f, zeHuman );
}

IHandleEntity *EntityHandle( edict_t *entity )
{
    IServerNetworkable *network = entity != NULL && !entity->IsFree() && entity->GetUnknown() != NULL
        ? entity->GetNetworkable() : NULL;
    return network != NULL ? network->GetEntityHandle() : NULL;
}

KeyValues *LoadBulletScript( const char *name )
{
#if defined( AGPB_GAME_CSCZS ) || defined( AGPB_GAME_CSS )
    // [game-diff] The current CSCZS source's script format and ICE key are
    // verified in weapon_parse.cpp and cs_gamerules.h. Other target sources
    // have not been verified for this read-only damage estimate.
    if ( filesystem == NULL ) return NULL;
    KeyValues *data = new KeyValues( "WeaponDatafile" );
    char path[128]; V_snprintf( path, sizeof( path ), "scripts/%s.txt", name );
    if ( data->LoadFromFile( filesystem, path, "MOD" ) ) return data;
    V_snprintf( path, sizeof( path ), "scripts/%s.ctx", name );
    FileHandle_t file = filesystem->Open( path, "rb", "MOD" );
    if ( file == FILESYSTEM_INVALID_HANDLE ) { data->deleteThis(); return NULL; }
    const int size = filesystem->Size( file );
    CUtlVector<unsigned char> buffer;
    if ( size <= 0 || size > 1024 * 1024 ) { filesystem->Close( file ); data->deleteThis(); return NULL; }
    buffer.SetCount( size + 1 );
    const int read = filesystem->Read( buffer.Base(), size, file );
    filesystem->Close( file );
    if ( read != size ) { data->deleteThis(); return NULL; }
    IceKey ice( 0 ); ice.set( (const unsigned char *)"d7NSuLq2" );
    const int blockSize = ice.blockSize();
    if ( blockSize != 8 ) { data->deleteThis(); return NULL; }
    for ( int at = 0; at + blockSize <= size; at += blockSize )
    {
        unsigned char decoded[8]; ice.decrypt( buffer.Base() + at, decoded );
        V_memcpy( buffer.Base() + at, decoded, sizeof( decoded ) );
    }
    buffer[size] = 0;
    if ( data->LoadFromBuffer( path, (const char *)buffer.Base(), filesystem, "MOD" ) ) return data;
    data->deleteThis();
#else
    (void)name;
#endif
    return NULL;
}

bool ReadBulletProfile( edict_t *weapon, AgPBBullet::Profile &profile, const char **ammo = NULL )
{
    if ( ammo != NULL ) *ammo = "unknown";
    const char *name = weapon != NULL ? weapon->GetClassName() : NULL;
    if ( name == NULL || Q_strnicmp( name, "weapon_", 7 ) != 0 || Q_strlen( name ) >= 64 ) return false;
    struct CachedProfile { char name[64], ammo[64]; bool valid; AgPBBullet::Profile profile; };
    static CUtlVector<CachedProfile> cache;
    static unsigned int mapSerial = 0;
    if ( mapSerial != AgPB_MapSerial() ) { cache.RemoveAll(); mapSerial = AgPB_MapSerial(); }
    int index = -1;
    for ( int i = 0; i < cache.Count(); ++i ) if ( Q_stricmp( cache[i].name, name ) == 0 ) { index = i; break; }
    if ( index < 0 )
    {
        CachedProfile entry;
        V_strncpy( entry.name, name, sizeof( entry.name ) ); V_strncpy( entry.ammo, "unknown", sizeof( entry.ammo ) ); entry.valid = false;
        KeyValues *data = LoadBulletScript( name );
        if ( data != NULL )
        {
            struct AmmoName { const char *name; AgPBBullet::Ammo type; };
            const AmmoName names[] = {
                { "BULLET_PLAYER_50AE", AgPBBullet::Ammo::AE50 }, { "BULLET_PLAYER_762MM", AgPBBullet::Ammo::MM762 },
                { "BULLET_PLAYER_556MM", AgPBBullet::Ammo::MM556 }, { "BULLET_PLAYER_556MM_BOX", AgPBBullet::Ammo::MM556 },
                { "BULLET_PLAYER_338MAG", AgPBBullet::Ammo::Mag338 }, { "BULLET_PLAYER_9MM", AgPBBullet::Ammo::MM9 },
                { "BULLET_PLAYER_BUCKSHOT", AgPBBullet::Ammo::Buckshot }, { "BULLET_PLAYER_45ACP", AgPBBullet::Ammo::ACP45 },
                { "BULLET_PLAYER_357SIG", AgPBBullet::Ammo::Sig357 }, { "BULLET_PLAYER_57MM", AgPBBullet::Ammo::MM57 }
            };
            const char *ammoName = data->GetString( "primary_ammo", "None" );
            V_strncpy( entry.ammo, ammoName, sizeof( entry.ammo ) );
            AgPBBullet::Ammo ammo = AgPBBullet::Ammo::Unknown;
            for ( const AmmoName &known : names ) if ( Q_stricmp( ammoName, known.name ) == 0 ) { ammo = known.type; break; }
            const AgPBBullet::AmmoParameters parameters = AgPBBullet::AmmoProfile( ammo );
            entry.profile.power = parameters.power; entry.profile.penetrationDistance = parameters.distance;
            entry.profile.count = data->GetInt( "Penetration", 1 ); entry.profile.damage = float( data->GetInt( "Damage", 42 ) );
            entry.profile.range = data->GetFloat( "Range", 8192.0f ); entry.profile.rangeModifier = data->GetFloat( "RangeModifier", 0.98f );
            entry.valid = ammo != AgPBBullet::Ammo::Unknown && entry.profile.count >= 0 && entry.profile.count <= 16 &&
                std::isfinite( entry.profile.range ) && entry.profile.range > 0.0f && entry.profile.range <= MAX_TRACE_LENGTH &&
                std::isfinite( entry.profile.damage ) && entry.profile.damage > 0.0f &&
                std::isfinite( entry.profile.rangeModifier ) && entry.profile.rangeModifier > 0.0f && entry.profile.rangeModifier <= 1.0f;
            data->deleteThis();
        }
        index = cache.AddToTail( entry );
        if ( agpb_combat_debug.GetBool() )
            META_CONPRINTF( "[AgPB] ZE bullet profile %s: %s range=%.0f damage=%.1f\n",
                name, entry.valid ? "loaded" : "unavailable", entry.profile.range, entry.profile.damage );
    }
    if ( ammo != NULL ) *ammo = cache[index].ammo;
    if ( !cache[index].valid ) return false;
    profile = cache[index].profile;
    const BotNetVar *modeField = AgPB_FindEntityNetVar( weapon, "m_weaponMode" );
    if ( modeField == NULL || modeField->type != DPT_Int ) return false;
    const bool secondary = AgPB_ReadNetVarInt( weapon, "m_weaponMode", 0 ) != 0;
    if ( secondary )
    {
        // Glock PrimaryAttack passes Primary_Mode even in burst setting;
        // its later scheduled FireBurst rounds own the secondary18/.9 change.
        if ( NamedWeapon( weapon, "weapon_m4a1" ) ) profile.rangeModifier = 0.95f;
        else if ( NamedWeapon( weapon, "weapon_usp" ) ) profile.damage = 30.0f;
    }
    return true;
}

struct BulletReadback
{
    uintp owner = (uintp)INVALID_EHANDLE_INDEX, target = (uintp)INVALID_EHANDLE_INDEX;
    const char *reason = "none";
    bool allowed = false;
    float damage = -1.0f, observedAt = -1.0f, nextLog = 0.0f;
};
static BulletReadback s_BulletReadback[MAX_EDICTS];

bool FireRayAllowed( const BotEngineContext &ctx, edict_t *self, edict_t *target, edict_t *weapon,
                     const Vector &eye, const Vector &direction )
{
    IPlayerInfo *info = ctx.pPlayerInfoManager->GetPlayerInfo( target );
    IHandleEntity *handle = EntityHandle( target );
    if ( info == NULL || handle == NULL || !direction.IsValid() || !eye.IsValid() ) return false;
    Vector forward = direction;
    if ( VectorNormalize( forward ) < 0.01f ) return false;
    const Vector origin = info->GetAbsOrigin(), mins = info->GetPlayerMins(), maxs = info->GetPlayerMaxs();
    const Vector center = origin + ( mins + maxs ) * 0.5f, half = ( maxs - mins ) * 0.5f;
    const float farDepth = DotProduct( center - eye, forward ) +
        fabsf( forward.x ) * half.x + fabsf( forward.y ) * half.y + fabsf( forward.z ) * half.z;
    if ( !std::isfinite( farDepth ) || farDepth <= 0.0f ) return false;

    AgPBBullet::Profile profile;
    const bool known = ReadBulletProfile( weapon, profile );
    const float range = known ? profile.range : float( MAX_TRACE_LENGTH );
    const Vector end = eye + forward * range;
    CombatTraceFilter filter( EntityHandle( self ), target );
    Ray_t ray; ray.Init( eye, end );
    trace_t hit;
    ctx.pTrace->TraceRay( ray, BulletTraceMask, &filter, &hit );
    // Only extend the selected zombie's hitbox trace. Compare real distances
    // so the extension cannot move a player ahead of a wall.
    Ray_t extended; extended.Init( eye, end + forward * 40.0f );
    trace_t clipped;
    ctx.pTrace->ClipRayToEntity( extended, BulletTraceMask, handle, &clipped );
    if ( !hit.startsolid && !hit.allsolid &&
         AgPBCombatVisibility::PlayerClipIsCloser( clipped.fraction, range + 40.0f, hit.fraction, range ) )
    {
        clipped.fraction *= ( range + 40.0f ) / range;
        hit = clipped;
    }

    BulletReadback &probe = s_BulletReadback[ctx.pEngine->IndexOfEdict( self )];
    probe.owner = AgPB_RefEHandle( self );
    probe.target = AgPB_RefEHandle( target );
    probe.damage = -1.0f;
    probe.observedAt = gpGlobals->curtime;
    const auto finish = [&]( bool allowed, const char *reason ) {
        if ( agpb_combat_debug.GetBool() && !allowed && probe.observedAt >= probe.nextLog &&
             ( probe.allowed || probe.reason != reason ) )
        {
            META_CONPRINTF( "[AgPB] ZE shot ent=%d target=%d blocked=%s\n",
                ctx.pEngine->IndexOfEdict( self ), ctx.pEngine->IndexOfEdict( target ), reason );
            probe.nextLog = probe.observedAt + 1.0f;
        }
        probe.allowed = allowed;
        probe.reason = reason;
        return allowed;
    };
    if ( hit.startsolid || hit.allsolid || !hit.endpos.IsValid() ) return finish( false, "solid-start" );
    if ( hit.fraction >= 1.0f ) return finish( range >= farDepth, range >= farDepth ? "clear-miss" : "out-of-range" );
    edict_t *entity = hit.m_pEnt != NULL ? ctx.pGameEnts->BaseEntityToEdict( hit.m_pEnt ) : NULL;
    if ( entity == target )
    {
        if ( known )
        {
            AgPBBullet::State bullet( profile );
            if ( !AgPBBullet::ApplyImpact( bullet, hit.fraction ) ) return finish( false, "damage-exhausted" );
            probe.damage = bullet.damage;
        }
        return finish( true, "direct-target" );
    }
    // Aim noise may miss into the world beyond the target. Never probe through cover.
    if ( entity != NULL && ctx.pEngine->IndexOfEdict( entity ) == 0 &&
         AgPBCombatVisibility::ShotAllowed( true, false, AgPBCombatVisibility::RayHit::World,
             DotProduct( hit.endpos - eye, forward ), farDepth ) )
        return finish( true, "world-behind-target" );
    return finish( false, "cover" );
}
}

void CAgPB::InitializeCombatSkill( int skill )
{
    if ( skill == -1 )
    {
        const int difficulty = agpb_difficulty.GetInt();
        if ( difficulty != -1 )
        {
            SetDifficulty( clamp( difficulty, 0, 4 ) );
            return;
        }
        skill = RandomInt( 1, 100 );
    }

    if ( !SetSkill( skill ) )
        return;
    for ( int difficulty = 0; difficulty <= 4; ++difficulty )
    {
        if ( skill <= AgPBCombatSkill::DifficultyRange( difficulty ).maximum )
        {
            m_iCombatDifficulty = difficulty;
            break;
        }
    }
}

bool CAgPB::SetSkill( int skill )
{
    if ( skill < 1 || skill > 100 ) return false;
    m_iCombatSkill = skill;
    m_iCombatDifficulty = -1;
    ClearCombat( "skill" );
    return true;
}

bool CAgPB::SetDifficulty( int difficulty )
{
    if ( difficulty < 0 || difficulty > 4 ) return false;
    const AgPBCombatSkill::Range range = AgPBCombatSkill::DifficultyRange( difficulty );
    SetSkill( RandomInt( range.minimum, range.maximum ) );
    m_iCombatDifficulty = difficulty;
    UpdateDifficultyClanTag();
    return true;
}

void CAgPB::ClearCombat( const char *reason, bool keepReaction )
{
    m_uCombatEnemy = m_uCombatWeapon = (uintp)INVALID_EHANDLE_INDEX;
    m_iCombatEnemyUserId = 0;
    m_iCombatLastClip = -1;
    m_uCombatOwnerToken = 0;
    m_flCombatAimError = 0.0f;
    m_bCombatRelease = false;
    if ( !keepReaction ) m_flCombatSurpriseUntil = m_flCombatAlertUntil = 0.0f;
    m_flCombatFirePause = 0.0f;
    m_flNextBurstRequest = 0.0f;
    m_vCombatAimDeviation.Init();
    m_bCombatPerfectAim = false;
    m_pszCombatState = reason;
    AgPBFiring::Reset( m_CombatFire );
    m_pszCombatFire = "idle";
    m_bCombatFireHold = false;
}

void CAgPB::SetCombat( bool enable )
{
    m_bCombatEnabled = enable;
    edict_t *breakWeapon = HandleToEdict( m_uBreakWeapon );
    if ( breakWeapon != NULL ) m_iBreakClip = WeaponClip( breakWeapon );
    m_bBreakKnifePending = false;
    if ( m_uBreakTaskToken != 0 ) m_bBreakRelease = true;
    ClearCombat( enable ? "enabled" : "disabled" );
    ResetWeaponSelection( enable ? "enabled" : "disabled" );
    // The next command starts with released attack; a partially settled route
    // must still satisfy a full uninterrupted navigation settling interval.
    m_flRouteSettleSince = -1.0f;
    ResetRouteProgress( gpGlobals != NULL ? gpGlobals->curtime : 0.0f );
}

bool CAgPB::CombatAimPoint( edict_t *target, const Vector &eye, Vector &point, bool requireViewCone, unsigned int *visibility ) const
{
    using namespace AgPBCombatVisibility;
    if ( visibility != NULL ) *visibility = 0;
    IPlayerInfo *info = m_Ctx.pPlayerInfoManager->GetPlayerInfo( target );
    if ( info == NULL ) return false;
    const Vector origin = info->GetAbsOrigin(), mins = info->GetPlayerMins(), maxs = info->GetPlayerMaxs();
    if ( !origin.IsValid() || !mins.IsValid() || !maxs.IsValid() ||
         maxs.x <= mins.x || maxs.y <= mins.y || maxs.z <= mins.z ) return false;
    const Vector body = origin + ( mins + maxs ) * 0.5f;
    if ( requireViewCone && !InsideViewCone( *this, eye, body ) ) return false;
    Vector headOffset;
    const bool headKnown = ViewOffset( target, headOffset );
    Vector spots[SpotCount];
    spots[Body] = body; spots[Head] = headKnown ? origin + headOffset : body;
    // Bounded partial-body proxies use only public collision bounds/view
    // offset. A sample is useful only when its own trace first hits
    // this target; bounds alone never imply an exposed hitbox.
    const float height = maxs.z - mins.z;
    const float width = MIN( maxs.x - mins.x, maxs.y - mins.y ) * 0.5f;
    const Vector feet = origin + Vector( ( mins.x + maxs.x ) * 0.5f, ( mins.y + maxs.y ) * 0.5f, mins.z );
    Vector side( -( body - eye ).y, ( body - eye ).x, 0.0f );
    if ( VectorNormalize( side ) < 0.01f ) side.Init( 1.0f, 0.0f, 0.0f );
    spots[UpperBody] = feet + Vector( 0, 0, height * 0.70f );
    spots[LeftShoulder] = feet + Vector( 0, 0, height * 0.72f ) + side * width * 0.80f;
    spots[RightShoulder] = feet + Vector( 0, 0, height * 0.72f ) - side * width * 0.80f;
    spots[LeftTorso] = feet + Vector( 0, 0, height * 0.48f ) + side * width * 0.80f;
    spots[RightTorso] = feet + Vector( 0, 0, height * 0.48f ) - side * width * 0.80f;
    spots[LowerBody] = feet + Vector( 0, 0, height * 0.28f );
    spots[LeftLeg] = feet + Vector( 0, 0, height * 0.16f ) + side * width * 0.35f;
    spots[RightLeg] = feet + Vector( 0, 0, height * 0.16f ) - side * width * 0.35f;
    unsigned int visible = 0;
    const bool zeHuman = m_ZE.role == AgPBZRRole::Human;
    if ( VisibleSpot( m_Ctx, m_pEdict, target, eye, spots[Body], zeHuman ) ) visible |= Bit( Body );
    if ( headKnown && VisibleSpot( m_Ctx, m_pEdict, target, eye, spots[Head], zeHuman ) ) visible |= Bit( Head );
    // Center/head remain the cheap common path. Only probe partial body when
    // its center is covered, retaining the first proven fallback position.
    if ( ( visible & Bit( Body ) ) == 0 )
        for ( int i = UpperBody; i < SpotCount; ++i )
            if ( VisibleSpot( m_Ctx, m_pEdict, target, eye, spots[i], zeHuman ) ) { visible |= Bit( i ); break; }
    if ( visibility != NULL ) *visibility = Summary( visible );
    const int selected = SelectSpot( visible, false );
    if ( selected < 0 ) return false;
    point = spots[selected];
    return true;
}

edict_t *CAgPB::CurrentCombatWeapon( uintp &handle, bool &knife, int &clip, int &reserve ) const
{
    knife = false; clip = reserve = -1;
    edict_t *weapon = OwnedActiveWeapon( *this, handle );
    if ( weapon == NULL ) return NULL;
    const char *name = weapon->GetClassName();
    knife = name != NULL && Q_stricmp( name, "weapon_knife" ) == 0;
    if ( knife ) return weapon;
    clip = WeaponClip( weapon );
    const int ammoType = AgPB_ReadNetVarInt( weapon, "m_iPrimaryAmmoType", -1 );
    reserve = ammoType >= 0 ? GetNetVarArrayInt( "m_iAmmo", ammoType, -1 ) : -1;
    // Grenades/C4/unknown weapons are deliberately not fired as firearms.
    return clip > 0 || ( clip == 0 && reserve > 0 ) ? weapon : NULL;
}

void CAgPB::PauseCombatOwner( CGlobalVars *globals )
{
    // Grenade control suspends this tick's local movement and use deadlines.
    const float elapsed = globals->interval_per_tick;
    if ( m_flStuckCheckTime > 0.0f ) m_flStuckCheckTime += elapsed;
    if ( m_flStuckRecoveryUntil > 0.0f ) m_flStuckRecoveryUntil += elapsed;
    if ( m_flNextObstacleCheck > 0.0f ) m_flNextObstacleCheck += elapsed;
    if ( m_flTaskActionStarted > 0.0f ) m_flTaskActionStarted += elapsed;
    if ( m_flNextTaskUse > 0.0f ) m_flNextTaskUse += elapsed;
    if ( m_flBreakDeadline > 0.0f ) m_flBreakDeadline += elapsed;
    if ( m_flBreakNextAttack > 0.0f ) m_flBreakNextAttack += elapsed;
    // Combat ammunition is not progress against the suspended breakable.
    // Rebaseline its observer so resumption cannot charge player shots to it.
    edict_t *breakWeapon = HandleToEdict( m_uBreakWeapon );
    if ( breakWeapon != NULL ) m_iBreakClip = WeaponClip( breakWeapon );
    m_bBreakKnifePending = false;
    if ( m_uBreakTaskToken != 0 ) m_bBreakRelease = true;
    // Task deadlines and agent leases remain real game time, including CAMP.
    // Firing must not keep extending a finite holding task indefinitely.
    m_flRouteSettleSince = -1.0f;
}

void CAgPB::UpdateIdleWeaponZoom( CGlobalVars *globals, CBotCmd &cmd )
{
    using namespace AgPBFiring;
    const float now = globals->curtime;
    const bool active = m_bAutonomous || m_bRoam || HasRoute() || m_Tasks.Current().id != AgPBTaskId::Idle;
    if ( !IdleZoomDue( now, m_flCombatZoomCheckAt ) || !m_bCombatEnabled || !agpb_combat.GetBool() ||
         !active || m_ZE.role != AgPBZRRole::Human ||
         AgPB_IsRoundFrozen() ||
         ( GetNetVarInt( "m_fFlags" ) & ( FL_ONGROUND | FL_FROZEN ) ) != FL_ONGROUND ||
         GetNetVarInt( "movetype" ) != MOVETYPE_WALK || m_Ladder.Active() || m_bPendingJumpLaunch ||
         ( cmd.buttons & ( IN_ATTACK | IN_ATTACK2 | IN_USE | IN_RELOAD | IN_JUMP ) ) != 0 || cmd.weaponselect != 0 ||
         ( m_LastSubmittedCmd.buttons & IN_ATTACK2 ) != 0 || m_WeaponSelection.pendingKey != 0 ||
         NetVar_HandleIsValid( m_uBreakHandle ) ) return;

    // A temporary native unzoom must leave the cleanup eligible after rescope.
    const int fov = GetNetVarInt( "m_iFOV", -1 );
    if ( fov <= 0 || fov == GetNetVarInt( "m_iDefaultFOV", 90 ) ) return;

    uintp handle;
    edict_t *weapon = OwnedActiveWeapon( *this, handle );
    const WeaponZoom zoom = ReadWeaponZoom( *this, ClassifyWeapon( weapon ), now );
    if ( !IsZoomed( zoom.level ) || zoom.settling ) return;
    float playerAttack;
    if ( ReadFloat( m_pEdict, "m_flNextAttack", playerAttack ) && now >= playerAttack &&
         SecondaryAttackReady( weapon, now ) ) cmd.buttons |= IN_ATTACK2;
}

void CAgPB::ObserveCombatShots()
{
    // Confirm ammunition consumption before a killed/removed enemy releases
    // the overlay. Command counts alone are not evidence of an actual shot.
    edict_t *observedWeapon = HandleToEdict( m_uCombatWeapon );
    if ( observedWeapon != NULL && m_iCombatLastClip >= 0 )
    {
        const int clip = WeaponClip( observedWeapon );
        if ( clip >= 0 && clip < m_iCombatLastClip ) m_uCombatConfirmedShots += m_iCombatLastClip - clip;
        m_iCombatLastClip = clip;
    }
}

void CAgPB::TrackCombatWeapon( uintp weaponHandle, int clip )
{
    if ( m_uCombatWeapon != weaponHandle )
    {
        m_uCombatWeapon = weaponHandle; m_iCombatLastClip = clip; m_bCombatRelease = true;
        AgPBFiring::Reset( m_CombatFire );
        m_flCombatFirePause = 0.0f;
        m_flNextBurstRequest = 0.0f;
    }
}

bool CAgPB::ZEAimPoint( edict_t *target, Vector &point ) const
{
    Vector offset;
    return ViewOffset( m_pEdict, offset ) &&
        CombatAimPoint( target, m_pInfo->GetAbsOrigin() + offset, point, false );
}

void CAgPB::UpdateZECombat( CGlobalVars *globals, CBotCmd &cmd, edict_t *target, AgPBZRRole role )
{
    ObserveCombatShots();
    if ( !m_bCombatEnabled || !agpb_combat.GetBool() || role == AgPBZRRole::Unknown ||
         ( role != AgPBZRRole::Human && ( GetNetVarInt( "m_fFlags" ) & FL_ONGROUND ) == 0 ) ||
         GetNetVarInt( "movetype" ) == MOVETYPE_LADDER )
    {
        ClearCombat( "ze-inactive" );
        return;
    }

    const bool zombie = role == AgPBZRRole::Zombie;
    IPlayerInfo *enemy = ZEPlayer( target, zombie ? AgPBZRRole::Human : AgPBZRRole::Zombie );
    Vector offset;
    if ( !ViewOffset( m_pEdict, offset ) ) { ClearCombat( "eye-unavailable" ); return; }

    const Vector eye = m_pInfo->GetAbsOrigin() + offset;
    Vector point;
    unsigned int visibility = 0;
    if ( enemy == NULL || !CombatAimPoint( target, eye, point, false, &visibility ) )
    {
        if ( NetVar_HandleIsValid( m_uCombatEnemy ) ) ClearCombat( "ze-target-lost", !zombie );
        UpdateWeaponSelection( globals, cmd, NULL, 0.0f );
        return;
    }

    const uintp targetHandle = AgPB_RefEHandle( target );
    if ( !NetVar_HandleIsValid( targetHandle ) ) return;
    // A crowd can reorder the nearest visible zombie on every scan. Keep the
    // current reaction and trigger cadence until sight is actually lost.
    if ( !NetVar_HandleIsValid( m_uCombatEnemy ) )
    {
        // Brief occlusion stops firing immediately. Keep the original reaction
        // deadline so glimpses of the same push do not restart it every scan.
        const bool alert = !zombie && globals->curtime < m_flCombatAlertUntil;
        ClearCombat( "ze-acquired", alert );
        if ( !zombie && !alert )
        {
            const AgPBCombatSkill::Row row = AgPBCombatSkill::SkillRow( m_iCombatSkill );
            m_flCombatSurpriseUntil = globals->curtime + AgPBCombatSkill::ReactionDelay(
                RandomFloat( row.minReaction, row.maxReaction ), m_iCombatSkill, RandomInt( 0, 100 ) );
            m_bCombatRelease = true;
        }
        if ( !alert ) SendRadio( !zombie && m_pInfo->GetHealth() <= 40 ? AgPBRadio::NeedBackup : AgPBRadio::EnemySpotted, globals->curtime );
    }
    if ( !zombie ) m_flCombatAlertUntil = globals->curtime + 1.0f;
    m_uCombatEnemy = targetHandle;
    m_iCombatEnemyUserId = enemy->GetUserID();

    uintp weaponHandle;
    bool knife;
    int clip, reserve;
    edict_t *weapon = CurrentCombatWeapon( weaponHandle, knife, clip, reserve );
    TrackCombatWeapon( weaponHandle, clip );
    if ( UpdateWeaponSelection( globals, cmd, target, ( point - eye ).Length() ) ) return;
    if ( weapon == NULL || ( zombie ? !knife : !AgPBFiring::Supported( ClassifyWeapon( weapon ) ) ) )
    {
        m_pszCombatState = "weapon-unavailable";
        return;
    }
    if ( !zombie )
    {
        AimAndFire( globals, cmd, target, eye, point, visibility, weapon, knife, clip, reserve );
        return;
    }

    // EBot DefaultUpdate looks at the enemy and KnifeAttack requests a button.
    // The native knife traces from the submitted eye angles and owns cooldowns.
    QAngle facing;
    VectorAngles( point - eye, facing );
    cmd.viewangles.Init( clamp( AngleNormalize( facing.x ), -89.0f, 89.0f ), AngleNormalize( facing.y ), 0.0f );
    m_bCombatRelease = false;
    m_pszCombatState = "aiming";
    m_pszCombatFire = "idle";
    if ( !AgPBZEMelee::InKnifeRange( ( enemy->GetAbsOrigin() - m_pInfo->GetAbsOrigin() ).Length2DSqr() ) ) return;

    const bool slash = AgPBZEMelee::Slash( RandomInt( 1, 100 ) );
    cmd.buttons |= slash ? IN_ATTACK : IN_ATTACK2;
    m_pszCombatState = "firing";
    m_pszCombatFire = slash ? "knife-slash" : "knife-stab";
    ++m_uCombatAttackCommands;
}

void CAgPB::AimAndFire( CGlobalVars *globals, CBotCmd &cmd, edict_t *target, const Vector &eye, Vector point,
                       unsigned int visibility, edict_t *weapon, bool knife, int clip, int reserve )
{
    const float now = globals->curtime;
    const AgPBFiring::Weapon weaponKind = ClassifyWeapon( weapon );
    const WeaponZoom zoom = ReadWeaponZoom( *this, weaponKind, now );
    if ( AgPBFiring::SupportsZoom( weaponKind ) ) m_flCombatZoomCheckAt = now;
    IPlayerInfo *enemyInfo = m_Ctx.pPlayerInfoManager->GetPlayerInfo( target );
    const Vector enemyOrigin = enemyInfo->GetAbsOrigin();
    const Vector enemyMins = enemyInfo->GetPlayerMins(), enemyMaxs = enemyInfo->GetPlayerMaxs();
    // Keep the skill preference only when the head itself is exposed.
    const bool preferHead = AgPBCombatSkill::AimAtHead( m_iCombatSkill, RandomInt( 30, 80 ),
        NamedWeapon( weapon, "weapon_awp" ), enemyInfo->GetHealth() );
    Vector headOffset;
    if ( preferHead && ( visibility & AgPBCombatVisibility::HeadVisible ) != 0 && ViewOffset( target, headOffset ) )
        point = enemyOrigin + headOffset;
    if ( AgPB_ReadNetVarInt( target, "m_fFlags" ) & FL_DUCKING )
    {
        const Vector adjusted = point - Vector( 0, 0, 1.0f );
        if ( VisibleSpot( m_Ctx, m_pEdict, target, eye, adjusted, true ) ) point = adjusted;
    }
    const Vector idealPoint = point;
    if ( AgPBCombatSkill::HasAimNoise( m_iCombatSkill ) )
        for ( int axis = 0; axis < 3; ++axis )
            point[axis] += AgPBCombatSkill::RelativeNoise( enemyMins[axis], enemyMaxs[axis], RandomFloat( 0.0f, 1.0f ) );
    Vector punch( 0, 0, 0 );
    if ( !knife && !ReadVector( m_pEdict, "m_vecPunchAngle", punch ) )
    { m_pszCombatState = "punch-unavailable"; return; }
    QAngle wanted; VectorAngles( point - eye, wanted );
    // Source CS fires along EyeAngles + 2 * punch; preserve the verified
    // Source compensation while porting SyPB's difficulty decision policy.
    wanted.x = clamp( AngleNormalize( wanted.x - 2.0f * punch.x ), -89.0f, 89.0f );
    wanted.y = AngleNormalize( wanted.y - 2.0f * punch.y );
    const AgPBCombatSkill::View current = { GetNetVarFloat( "m_angEyeAngles[0]" ), GetNetVarFloat( "m_angEyeAngles[1]" ) };
    Vector toAim = point - eye, currentForward;
    VectorNormalize( toAim );
    AngleVectors( QAngle( current.pitch, current.yaw, 0 ), &currentForward );
    const bool wantsFire = AgPBCombatSkill::WantsFire( now >= m_flCombatSurpriseUntil, DotProduct( currentForward, toAim ) );
    const bool sniper = SniperWeapon( weapon );
    const bool inViewCone = InsideViewCone( *this, eye, point );
    const float previousDeviation = m_vCombatAimDeviation.Length();
    float predictedPitch = 0.0f, predictedYaw = 0.0f;
    // The cast after integer skill/100 is intentional in SyPB: anticipation
    // applies at100 only and only during the spring (not the perfect) branch.
    if ( m_iCombatSkill == 100 )
    {
        Vector enemyVelocity;
        if ( ReadVector( target, "m_vecVelocity", enemyVelocity ) )
        {
            QAngle oldDirection, newDirection;
            VectorAngles( point - m_pInfo->GetAbsOrigin(), oldDirection );
            VectorAngles( point - m_pInfo->GetAbsOrigin() + 1.5f * globals->interval_per_tick * enemyVelocity, newDirection );
            predictedPitch = AngleDiff( newDirection.x, oldDirection.x ) * 0.45f * 2.2f;
            predictedYaw = AngleDiff( newDirection.y, oldDirection.y ) * 0.45f * 2.2f;
        }
    }
    const AgPBCombatSkill::View view = AgPBCombatSkill::StepAim( current,
        AgPBCombatSkill::View{ wanted.x, wanted.y }, predictedPitch, predictedYaw,
        globals->interval_per_tick, m_iCombatSkill, wantsFire, sniper, inViewCone,
        previousDeviation, AgPBFiring::IsZoomed( zoom.level ) && !zoom.resuming );
    m_bCombatPerfectAim = AgPBCombatSkill::PerfectAim( m_iCombatSkill, wantsFire, sniper );
    m_vCombatAimDeviation.Init( AngleDiff( wanted.x + predictedPitch, current.pitch ),
        AngleDiff( wanted.y + predictedYaw, current.yaw ), 0 );
    cmd.viewangles.Init( view.pitch, view.yaw, 0 );
    m_flCombatAimError = MAX( fabsf( AngleDiff( wanted.x, view.pitch ) ), fabsf( AngleDiff( wanted.y, view.yaw ) ) );
    m_pszCombatState = now < m_flCombatSurpriseUntil ? "reacting" : "aiming";
    const bool reloadIntent = !knife && reserve > 0 && ( clip == 0 || m_bCombatReloadRequested );
    float playerAttack = 0.0f, weaponAttack = 0.0f;
    const bool knownPlayerAttack = ReadFloat( m_pEdict, "m_flNextAttack", playerAttack );
    const bool knownTimers = knownPlayerAttack &&
        ReadFloat( weapon, "m_flNextPrimaryAttack", weaponAttack );
    const bool nativeReady = knownTimers && now >= playerAttack && now >= weaponAttack;
    const bool aligning = m_bCombatRelease;
    m_bCombatRelease = false; // Only acquisition/equipment ownership releases a command.
    AgPBFiring::Input fire;
    fire.weapon = weaponKind; fire.now = now; fire.distance = ( point - eye ).Length();
    fire.skill = m_iCombatSkill; fire.previousAttack = ( m_LastSubmittedCmd.buttons & IN_ATTACK ) != 0;
    fire.canAttack = nativeReady; fire.reacted = wantsFire && !aligning && knownTimers;
    fire.clipReady = knife || clip > 0; fire.reloading = reloadIntent;
    fire.visibility = AgPBCombatVisibility::Summary( visibility ); fire.randomUnit = RandomFloat( 0.0f, 1.0f );
    if ( reloadIntent && nativeReady ) cmd.buttons |= IN_RELOAD;
    // Existing DoFirePause timers are consulted by FireWeapon on a fresh
    // ThinkFrame only. A successful sniper request sets now+0.1 but retains
    // this decision's button until the next frame, including native cooldown.
    fire.paused = AgPBFiring::DecisionDue( m_CombatFire, fire ) &&
        !knife && fire.distance >= 256.0f && now < m_flCombatFirePause;
    Vector fireDirection;
    AngleVectors( QAngle( view.pitch + 2.0f * punch.x, view.yaw + 2.0f * punch.y, 0 ), &fireDirection );
    fire.lineClear = knife ? AgPB_ObstacleMeleeClear( m_Ctx, m_pEdict, target, eye, eye + fireDirection ) :
        FireRayAllowed( m_Ctx, m_pEdict, target, weapon, eye, fireDirection );
    const bool shotEligible = fire.reacted && fire.lineClear && fire.clipReady && !reloadIntent;
    const bool burstSwitch = shotEligible &&
        now >= m_flNextBurstRequest && now >= m_CombatFire.nextShotAt &&
        ( m_LastSubmittedCmd.buttons & IN_ATTACK2 ) == 0 &&
        AgPBFiring::DecisionDue( m_CombatFire, fire ) && BurstSwitchReady( *this, weapon, fire, playerAttack );
    const auto zoomAction = AgPBFiring::CombatZoomAction( fire.weapon, ( idealPoint - eye ).Length(), fire.skill, zoom.level );
    const bool closeZoom = zoomAction == AgPBFiring::ZoomAction::Close;
    // A confirmed close target can warrant unzooming even before a clear shot.
    const bool zoomWaiting = ( closeZoom && !reloadIntent ) ||
        ( shotEligible && ( zoomAction == AgPBFiring::ZoomAction::Open || zoom.resuming || zoom.settling ) );
    // Do not let a held rifle repeatedly restart the native cooldown before
    // the requested zoom edge can reach ItemPostFrame. This also allows a
    // two-stage sniper zoom to settle before the first shot.
    const bool zoomReady = closeZoom ? knownPlayerAttack && now >= playerAttack :
        nativeReady && now >= m_CombatFire.nextShotAt;
    const bool zoomSwitch = zoomWaiting && zoomAction != AgPBFiring::ZoomAction::None &&
        !zoom.resuming && !zoom.settling && zoomReady && ( m_LastSubmittedCmd.buttons & IN_ATTACK2 ) == 0 &&
        SecondaryAttackReady( weapon, now );
    // The mode command consumes this decision. Drop the primary latch so
    // the next shot gets a fresh recoil check with the observed mode.
    fire.paused = fire.paused || burstSwitch || zoomWaiting;
    AgPBFiring::Output proposal = AgPBFiring::Step( m_CombatFire, fire );
    const bool decisionTick = proposal.freshDecision;
    // DoFirePause belongs to a valid distant fire attempt. In particular, an
    // unreacted/blocked/semi-delay tick must not restart the sniper pause.
    if ( decisionTick && proposal.attack && !knife && fire.distance >= 256.0f )
    {
        if ( AgPBCombatSkill::RecoilExceeded( m_iCombatSkill, punch.x, punch.y, fire.distance ) )
        {
            if ( m_flCombatFirePause < now - 0.4f )
                m_flCombatFirePause = now + RandomFloat( 0.4f, AgPBCombatSkill::RecoilPauseMaximum( m_iCombatSkill ) );
            fire.paused = true;
        }
        if ( fire.paused ) proposal = AgPBFiring::Step( m_CombatFire, fire );
    }
    m_pszCombatFire = AgPBFiring::ReasonName( proposal.reason ); m_bCombatFireHold = proposal.hold;
    if ( burstSwitch )
    {
        // Source consumes secondary attack before primary in ItemPostFrame.
        // Future switch decisions read the actual mode. Native weapon code
        // schedules the remaining bullets when primary attack starts.
        cmd.buttons |= IN_ATTACK2;
        m_flNextBurstRequest = now + 0.3f;
        m_pszCombatFire = "burst-switch";
        m_bCombatFireHold = false;
        m_pszCombatState = "burst-switch";
    }
    else if ( zoomWaiting )
    {
        if ( zoomSwitch ) cmd.buttons |= IN_ATTACK2;
        m_pszCombatState = m_pszCombatFire = zoomSwitch ? "zoom-switch" : "zoom-wait";
        m_bCombatFireHold = false;
    }
    else if ( proposal.attack ) { cmd.buttons |= IN_ATTACK; m_pszCombatState = "firing"; }
    else if ( reloadIntent ) m_pszCombatState = "reloading";
    else if ( fire.paused ) m_pszCombatState = "recoil-pause";
    else if ( !fire.lineClear ) m_pszCombatState = "fire-blocked";
    const bool submittedAttack = ( cmd.buttons & IN_ATTACK ) != 0;
    AgPBFiring::Commit( m_CombatFire, fire, proposal, submittedAttack );
    if ( submittedAttack ) ++m_uCombatAttackCommands;
}

void CAgPB::ReportCombat() const
{
    const float now = gpGlobals != NULL ? gpGlobals->curtime : 0.0f;
    edict_t *target = HandleToEdict( m_uCombatEnemy );
    RouteReport( "combat v=1 enabled=%d global=%d state=%s enemy=0x%llX ent=%d userid=%d enemyhp=%d weapon=0x%llX clip=%d aimerror=%.3f attackcmds=%u shots=%u release=%d task=%s token=%llu owner=%llu routeowner=%llu goal=%d hop=%d node=%d",
        m_bCombatEnabled ? 1 : 0, agpb_combat.GetBool() ? 1 : 0, m_pszCombatState,
        (unsigned long long)m_uCombatEnemy, NetVar_HandleIsValid( m_uCombatEnemy ) ? NetVar_HandleEntry( m_uCombatEnemy ) : -1,
        m_iCombatEnemyUserId, target != NULL ? AgPB_ReadNetVarInt( target, "m_iHealth", -1 ) : -1,
        (unsigned long long)m_uCombatWeapon, m_iCombatLastClip, m_flCombatAimError,
        m_uCombatAttackCommands, m_uCombatConfirmedShots, m_bCombatRelease ? 1 : 0,
        AgPBTaskName( m_Tasks.Current().id ), (unsigned long long)m_Tasks.Current().token,
        (unsigned long long)m_uCombatOwnerToken, (unsigned long long)m_uRouteTaskToken, m_iGoalWaypoint,
        m_iRouteIndex, RouteNode( m_iRouteIndex ) );
    const AgPBCombatSkill::Row row = AgPBCombatSkill::SkillRow( m_iCombatSkill );
    RouteReport( "combat skill: difficulty=%d skill=%d bucket=%d reaction=(%.3f,%.3f) surprise=%.3f perfect=%d recoil=%d pause=%.3f",
        m_iCombatDifficulty, m_iCombatSkill, AgPBCombatSkill::Bucket( m_iCombatSkill ), row.minReaction, row.maxReaction,
        m_flCombatSurpriseUntil, m_bCombatPerfectAim ? 1 : 0, row.recoilAmount, m_flCombatFirePause );
    RouteReport( "combat fire: state=%s hold=%d next-ai=%.6f decision=%llu decision-next=%.6f",
        m_pszCombatFire, m_bCombatFireHold ? 1 : 0, m_CombatFire.nextShotAt,
        (unsigned long long)m_CombatFire.decisionId, m_CombatFire.nextDecisionAt );
    uintp heldHandle = (uintp)INVALID_EHANDLE_INDEX;
    edict_t *held = GetNetVarHandleValue( "m_hActiveWeapon", &heldHandle ) ? HandleToEdict( heldHandle ) : NULL;
    const AgPBFiring::Weapon heldKind = ClassifyWeapon( held );
    if ( AgPBFiring::SupportsBurstMode( heldKind ) )
        RouteReport( "combat burst: mode=%d remaining=%d retry-at=%.3f",
            AgPB_ReadNetVarInt( held, "m_bBurstMode", -1 ),
            AgPB_ReadNetVarInt( held, "m_iBurstShotsRemaining", -1 ), m_flNextBurstRequest );
    if ( AgPBFiring::SupportsZoom( heldKind ) )
    {
        const WeaponZoom zoom = ReadWeaponZoom( *this, heldKind, now );
        RouteReport( "combat zoom: fov=%d default-fov=%d scoped=%d resuming=%d settling=%d last-check=%.3f",
            GetNetVarInt( "m_iFOV", -1 ), GetNetVarInt( "m_iDefaultFOV", -1 ), AgPBFiring::IsZoomed( zoom.level ) ? 1 : 0,
            zoom.resuming ? 1 : 0, zoom.settling ? 1 : 0, m_flCombatZoomCheckAt );
    }
    AgPBBullet::Profile profile; const char *ammo = "unknown";
    const bool known = ReadBulletProfile( held, profile, &ammo );
    RouteReport( "weapon ballistics: known=%d class=%s ammo=%s base-damage=%.2f range=%.1f range-modifier=%.4f",
        known ? 1 : 0, held != NULL ? held->GetClassName() : "none", ammo, profile.damage, profile.range, profile.rangeModifier );
    if ( m_iIndex >= 1 && m_iIndex < MAX_EDICTS && s_BulletReadback[m_iIndex].owner == AgPB_RefEHandle( m_pEdict ) )
    {
        const BulletReadback &probe = s_BulletReadback[m_iIndex];
        RouteReport( "bullet estimate: allowed=%d reason=%s target=0x%llX age=%.2f remaining-base-damage=%.2f",
            probe.allowed ? 1 : 0, probe.reason, (unsigned long long)probe.target, now - probe.observedAt, probe.damage );
    }
}
