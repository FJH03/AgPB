#include "ze_entity_io.h"

#include <cstdlib>
#include <queue>
#include <utility>

namespace AgPBIO
{
namespace
{
void Normalize( std::string &text )
{
	const size_t first = text.find_first_not_of( " \t\r\n" );
	if ( first == std::string::npos ) { text.clear(); return; }
	text.erase( text.find_last_not_of( " \t\r\n" ) + 1 );
	text.erase( 0, first );
	for ( char &c : text )
		if ( c >= 'A' && c <= 'Z' ) c += 'a' - 'A';
}

float Number( const std::string &s )
{
	const float f = std::strtof( s.c_str(), nullptr );
	return f >= -1e9f && f <= 1e9f ? f : 0.0f;
}

// Edges point from a requested effect back to the particular event that can
// produce it. A relay receiving Disable cannot cause OnTrigger, for example.
enum Signal
{
	None, Clear, Break, Press, Touch, Open, Trigger, Move, Pass, HitMax, HitMin,
	Enable, Unlock, Alternate, Spawn, User1, User2, User3, User4, ReadValue,
	Test, Timer, Choice, Case1, DefaultCase = Case1 + 16, Signals
};
int Key( int i, Signal event ) { return i * Signals + event; }

bool Door( const Entity &e )
{
	return e.type == "func_door" || e.type == "func_door_rotating" || e.type == "prop_door_rotating";
}
bool Button( const Entity &e ) { return e.type == "func_button" || e.type == "func_rot_button"; }
bool TriggerVolume( const Entity &e ) { return e.type == "trigger_once" || e.type == "trigger_multiple"; }
bool Train( const Entity &e ) { return e.type == "func_tracktrain" || e.type == "func_train"; }
bool Track( const Entity &e ) { return e.type == "path_track" || e.type == "path_corner"; }
bool PhysicsBrush( const Entity &e )
{
	return e.type == "func_physbox" || e.type == "func_physbox_multiplayer";
}
bool Wall( const Entity &e )
{
	return e.type == "func_breakable" || e.type == "func_breakable_surf" || PhysicsBrush( e );
}
bool Solid( const Entity &e )
{
	return Wall( e ) || Door( e ) || e.type == "func_brush" || e.type == "func_wall_toggle" ||
		e.type == "func_movelinear" || e.type == "prop_dynamic" || e.type == "prop_dynamic_override";
}

Signal Event( const Entity &e, const std::string &name )
{
	if ( name.size() == 7 && name.compare( 0, 6, "onuser" ) == 0 && name[6] >= '1' && name[6] <= '4' )
		return Signal( User1 + name[6] - '1' );
	if ( e.type == "logic_case" )
	{
		if ( name == "ondefault" ) return DefaultCase;
		if ( name.compare( 0, 6, "oncase" ) == 0 )
		{
			const int n = int( Number( name.substr( 6 ) ) );
			if ( n >= 1 && n <= 16 ) return Signal( Case1 + n - 1 );
		}
	}
	if ( e.type == "logic_compare" && ( name == "onequalto" || name == "onnotequalto" ||
	     name == "ongreaterthan" || name == "onlessthan" ) ) return Test;
	if ( e.type == "logic_branch" && ( name == "ontrue" || name == "onfalse" ) ) return Test;
	if ( e.type.compare( 0, 7, "filter_" ) == 0 && ( name == "onpass" || name == "onfail" ) ) return Test;
	if ( e.type == "logic_timer" && ( name == "ontimer" || name == "ontimerhigh" || name == "ontimerlow" ) ) return Timer;
	if ( e.type == "math_counter" && name == "ongetvalue" ) return ReadValue;
	if ( Wall( e ) && name == "onbreak" ) return Break;
	if ( TriggerVolume( e ) && ( name == "onstarttouch" || name == "onstarttouchall" || name == "ontrigger" ) ) return Touch;
	if ( Button( e ) && ( name == "onpressed" || name == "onin" ) ) return Press;
	if ( ( Door( e ) || e.type == "func_movelinear" ) && ( name == "onopen" || name == "onfullyopen" ) ) return Open;
	if ( e.type == "logic_relay" && name == "ontrigger" ) return Trigger;
	if ( e.type == "math_counter" && name == "onhitmax" ) return HitMax;
	if ( e.type == "math_counter" && name == "onhitmin" ) return HitMin;
	if ( Track( e ) && name == "onpass" ) return Pass;
	if ( ( e.type == "point_template" && name == "onentityspawned" ) ||
	     ( e.type == "env_entity_maker" && name == "onentityspawned" ) ) return Spawn;
	return None;
}

Signal Effect( const Entity &to, const Output &out )
{
	const std::string &s = out.input;
	if ( s.size() == 9 && s.compare( 0, 8, "fireuser" ) == 0 && s[8] >= '1' && s[8] <= '4' )
		return Signal( User1 + s[8] - '1' );
	if ( s == "kill" || s == "killhierarchy" ) return Solid( to ) ? Clear : None;
	if ( to.type == "logic_case" )
	{
		if ( s == "pickrandom" || s == "pickrandomshuffle" ) return Choice;
		if ( s == "invalue" )
		{
			if ( out.argument.empty() ) return Choice;
			for ( int n = 1; n <= 16; ++n )
			{
				const auto match = to.cases.find( n );
				if ( match != to.cases.end() && match->second == out.argument ) return Signal( Case1 + n - 1 );
			}
			return DefaultCase;
		}
	}
	if ( to.type == "logic_timer" && s == "firetimer" ) return Timer;
	if ( to.type == "logic_branch" && ( s == "test" || s == "setvaluetest" || s == "toggletest" ) ) return Test;
	if ( to.type == "logic_compare" && ( s == "compare" || s == "setvaluecompare" ) ) return Test;
	if ( to.type.compare( 0, 7, "filter_" ) == 0 && s == "testactivator" ) return Test;
	if ( to.type == "math_counter" && s == "getvalue" ) return ReadValue;
	if ( s == "enable" ) return Enable;
	if ( s == "unlock" ) return Unlock;
	if ( s == "disable" && to.type == "func_brush" ) return Clear;
	if ( s == "disablecollision" && Solid( to ) ) return Clear;
	if ( s == "break" && Wall( to ) ) return Break;
	if ( ( s == "open" || s == "openawayfrom" ) && ( Door( to ) || to.type == "func_movelinear" ) ) return Open;
	if ( s == "trigger" && to.type == "logic_relay" ) return Trigger;
	if ( s == "press" && Button( to ) ) return Press;
	if ( s == "forcespawn" && ( to.type == "env_entity_maker" || to.type == "point_template" ) ) return Spawn;
	if ( s == "enablealternatepath" && Track( to ) ) return Alternate;
	if ( Train( to ) && ( s == "startforward" || s == "resume" || s == "start" ||
	     ( ( s == "setspeed" || s == "setspeeddir" || s == "setspeedreal" ) && Number( out.argument ) > 0 ) ) ) return Move;
	if ( to.type == "math_counter" )
	{
		const float value = Number( out.argument );
		if ( s == "add" || s == "subtract" )
		{
			const float delta = s == "add" ? value : -value;
			return delta > 0 ? HitMax : delta < 0 ? HitMin : None;
		}
		if ( s == "setvalue" && to.minimum < to.maximum )
			return value >= to.maximum ? HitMax : value <= to.minimum ? HitMin : None;
	}
	return None;
}
}

bool Entity::Allows( int playerTeam ) const
{
	// Unknown filters cannot prove that a human bot may activate this entity.
	return filter.empty() || ( playerTeam > 0 && ( team > 0 ? team == playerTeam : team < 0 && -team != playerTeam ) );
}

void Entity::Read( std::string key, std::string value )
{
	Normalize( key );
	Normalize( value );
	if ( key == "classname" ) type = value;
	else if ( key == "targetname" ) name = value;
	else if ( key == "target" ) target = value;
	else if ( key == "landmark" ) landmark = value;
	else if ( key == "parentname" ) parent = value.substr( 0, value.find( ',' ) );
	else if ( key == "origin" )
	{
		const char *p = value.c_str();
		hasOrigin = true;
		for ( float *axis : { &origin.x, &origin.y, &origin.z } )
		{
			char *end = nullptr;
			*axis = std::strtof( p, &end );
			if ( end == p || !( *axis >= -1e9f && *axis <= 1e9f ) ) { hasOrigin = false; break; }
			p = end;
		}
	}
	else if ( key == "altpath" ) alternate = value;
	else if ( key == "entitytemplate" ) maker = value;
	else if ( key.size() == 6 && key.compare( 0, 4, "case" ) == 0 )
		cases[int( Number( key.substr( 4 ) ) )] = value;
	else if ( key.compare( 0, 8, "template" ) == 0 && key.size() == 10 ) members.push_back( value );
	else if ( key == "damagefilter" || ( key == "filtername" && filter.empty() ) ) filter = value;
	else if ( key == "hammerid" ) hammer = int( std::strtol( value.c_str(), nullptr, 10 ) );
	else if ( key == "spawnflags" ) flags = int( std::strtol( value.c_str(), nullptr, 10 ) );
	else if ( key == "material" ) immune = value == "7";
	else if ( key == "filterteam" ) team = int( Number( value ) );
	else if ( key == "negated" ) inverted = Number( value ) != 0 || value.compare( 0, 8, "disallow" ) == 0;
	else if ( key == "startdisabled" ) disabled = Number( value ) != 0;
	else if ( key == "solidity" ) solidity = int( Number( value ) );
	else if ( key == "startvalue" ) initial = Number( value );
	else if ( key == "min" ) minimum = Number( value );
	else if ( key == "max" ) maximum = Number( value );
	else if ( key.compare( 0, 2, "on" ) == 0 || key == "outvalue" || key == "outscalar" )
	{
		// Older BSPs use commas. ESC preserves commas inside an argument.
		const char separator = value.find( '\x1b' ) == std::string::npos ? ',' : '\x1b';
		std::string parts[5];
		size_t start = 0;
		for ( int i = 0; i < 5; ++i )
		{
			const size_t end = value.find( separator, start );
			parts[i] = value.substr( start, end - start );
			Normalize( parts[i] );
			if ( end == std::string::npos ) break;
			start = end + 1;
		}
		if ( parts[0].empty() || parts[1].empty() || parts[4] == "0" ) return;
		const float delay = Number( parts[3] );
		outputs.push_back( { key, parts[0], parts[1], parts[2], delay > 0 ? delay : 0.0f } );
	}
}

int Graph::ByHammer( int hammer ) const
{
	const auto it = ids.find( hammer );
	return it == ids.end() ? -1 : it->second;
}

const std::vector<Control> &Graph::Controls( int goal ) const
{
	static const std::vector<Control> empty;
	const auto it = controls.find( goal );
	return it == controls.end() ? empty : it->second;
}

const std::vector<Control> &Graph::PassageControls( int goal ) const
{
	return Controls( goal >= 0 && goal < int( entities.size() ) &&
	                 entities[goal].effect == EffectKind::Passage ? goal : -1 );
}

// Require a direct, delayed Open from a single automatic trigger. A
// relay, lock, second control or counter needs normal objective handling.
int Graph::TimedDoorTrigger( int goal, int team ) const
{
	const auto &links = PassageControls( goal );
	if ( links.size() != 1 || entities[goal].type != "func_door_rotating" ) return -1;
	const Control &link = links.front();
	const Entity &source = entities[link.source];
	if ( link.action != Action::Touch || link.conditional || link.counter >= 0 || link.delay <= 0 ||
	     source.type != "trigger_once" || source.disabled || !source.Allows( team ) ) return -1;
	for ( const Input &edge : incoming[goal] )
	{
		if ( edge.source != link.source ) continue;
		const Output &out = source.outputs[edge.output];
		if ( Event( source, out.event ) == Touch && out.input == "open" && out.delay > 0 ) return link.source;
	}
	return -1;
}

const std::vector<Control> &Graph::SupportControls( int goal ) const
{
	static const std::vector<Control> empty;
	const auto it = supportControls.find( goal );
	return it == supportControls.end() ? empty : it->second;
}

bool Graph::NearZombieLanding( float x, float y, float z ) const
{
	for ( const Point &p : landings )
	{
		const float dx = x - p.x, dy = y - p.y, dz = z - p.z;
		if ( dz >= -128 && dz <= 128 && dx * dx + dy * dy <= 512 * 512 ) return true;
	}
	return false;
}

void Graph::Build()
{
	landings.clear();
	ids.clear();
	controls.clear();
	supportControls.clear();
	deliveries.clear();
	buttonGroups.clear();
	shortcuts.clear();
	std::unordered_map<std::string, std::vector<int>> names;
	const int count = int( entities.size() );
	incoming.assign( count, {} );
	for ( int i = 0; i < count; ++i )
	{
		Entity &e = entities[i];
		e.advances = false;
		if ( !e.name.empty() ) names[e.name].push_back( i );
		if ( e.hammer > 0 && !ids.emplace( e.hammer, i ).second ) ids[e.hammer] = -1;
	}
	const auto resolve = [&]( const std::string &name, int self, const auto &visit ) {
		if ( name.empty() ) return;
		if ( name == "!self" ) { visit( self ); return; }
		if ( name[0] == '!' ) return;
		if ( name.back() == '*' )
		{
			if ( name.size() == 1 ) return;
			for ( const auto &entry : names )
				if ( !entry.first.compare( 0, name.size()-1, name, 0, name.size()-1 ) )
					for ( int id : entry.second ) visit( id );
			return;
		}
		const auto it = names.find( name );
		if ( it != names.end() ) for ( int id : it->second ) visit( id );
	};

	const auto unique = [&]( const std::string &name ) {
		const auto it = names.find( name );
		return it != names.end() && it->second.size() == 1 ? it->second.front() : -1;
	};
	// Only one-shot, player-operated objectives with a real failure chain.
	// A shared unlock and a simultaneous break make the start observable
	// without treating an arbitrary locked button as available.
	const auto failureCheck = [&]( const Entity &source, const char *event ) {
		for ( const Output &out : source.outputs )
		{
			if ( out.event != event || out.input != "kill" ) continue;
			const int check = unique( out.target );
			if ( check < 0 || entities[check].type != "trigger_once" || !entities[check].disabled ) continue;
			for ( const Output &alarm : entities[check].outputs )
			{
				const int hazard = unique( alarm.target );
				if ( hazard >= 0 && entities[hazard].type == "trigger_hurt" && alarm.input == "enable" )
					return check;
			}
		}
		return -1;
	};
	for ( const Entity &relay : entities )
	{
		if ( relay.type != "logic_relay" ) continue;
		for ( const Output &unlock : relay.outputs )
		{
			if ( unlock.event != "ontrigger" || unlock.input != "unlock" ) continue;
			const auto targets = names.find( unlock.target );
			if ( targets == names.end() || targets->second.size() < 2 ) continue;
			int witness = -1;
			for ( const Output &event : relay.outputs )
			{
				if ( event.event != unlock.event || event.delay != unlock.delay || event.input != "break" ) continue;
				const int source = unique( event.target );
				if ( source >= 0 && entities[source].type == "func_breakable" ) witness = source;
			}
			if ( witness < 0 ) continue;
			int counter = -1;
			std::vector<int> buttons;
			for ( int source : targets->second )
			{
				const Entity &button = entities[source];
				if ( button.type != "func_button" || !button.hasOrigin || ( button.flags & 3072 ) != 3072 ) break;
				bool locks = false;
				int sum = -1;
				for ( const Output &press : button.outputs )
				{
					if ( press.event != "onpressed" ) continue;
					if ( press.input == "lock" && press.target == "!self" ) locks = true;
					if ( press.input == "add" && Number( press.argument ) == 1 ) sum = unique( press.target );
				}
				if ( !locks || sum < 0 || ( counter >= 0 && counter != sum ) ) break;
				counter = sum;
				buttons.push_back( source );
			}
			if ( counter < 0 || buttons.size() != targets->second.size() ) continue;
			const Entity &total = entities[counter];
			if ( total.type != "math_counter" || total.initial != 0 || total.maximum != float( buttons.size() ) ) continue;
			const int failure = failureCheck( total, "onhitmax" );
			if ( failure >= 0 ) buttonGroups.push_back( { witness, failure, buttons } );
		}
	}
	for ( int zone = 0; zone < count; ++zone )
	{
		const Entity &area = entities[zone];
		if ( area.type != "trigger_once" || !( area.flags & 8 ) || !area.hasOrigin ) continue;
		const int filter = unique( area.filter );
		if ( filter < 0 || entities[filter].type != "filter_activator_name" || entities[filter].inverted ) continue;
		const int payload = unique( entities[filter].filter );
		if ( payload < 0 || !PhysicsBrush( entities[payload] ) ) continue;
		int item = payload;
		for ( int depth = 0; depth < count && item >= 0 && !entities[item].parent.empty(); ++depth )
			item = unique( entities[item].parent );
		if ( item < 0 || entities[item].type.compare( 0, 7, "weapon_" ) || !entities[item].hasOrigin ) continue;
		const int failure = failureCheck( area, "ontrigger" );
		if ( failure >= 0 ) deliveries.push_back( { item, payload, zone, failure } );
	}
	struct Link { int key; float delay; };
	std::unordered_map<int, std::vector<Link>> back;
	const auto link = [&]( int to, Signal effect, int from, Signal event, float delay = 0.0f ) {
		if ( effect != None ) back[Key( to, effect )].push_back( { Key( from, event ), delay } );
	};
	std::vector<int> goals;
	for ( int i = 0; i < count; ++i )
	{
		Entity &e = entities[i];
		if ( !e.filter.empty() )
		{
			const auto it = names.find( e.filter );
			e.team = 0;
			if ( it != names.end() && it->second.size() == 1 )
			{
				const Entity &filter = entities[it->second.front()];
				if ( filter.type == "filter_activator_team" )
					e.team = filter.inverted ? -filter.team : filter.team;
			}
		}
		if ( e.type == "trigger_teleport" && ( e.flags & 1 ) && e.hasOrigin && e.disabled &&
		     e.landmark.empty() && e.Allows( 3 ) && !e.Allows( 2 ) )
		{
			const int dest = unique( e.target );
			if ( dest >= 0 && entities[dest].hasOrigin && entities[dest].type == "info_teleport_destination" )
				shortcuts.push_back( { i, dest } );
		}
		// A teleport with an unknown filter may also admit zombies. Only use
		// this conservative estimate to veto stops, never to grant access.
		if ( e.type == "trigger_teleport" && ( e.flags & 1 ) && ( !e.team || e.Allows( 2 ) ) )
		{
			Point offset;
			if ( e.hasOrigin ) resolve( e.landmark, i, [&]( int id ) {
				const Entity &anchor = entities[id];
				if ( anchor.hasOrigin ) offset = { e.origin.x - anchor.origin.x,
					e.origin.y - anchor.origin.y, e.origin.z - anchor.origin.z };
			} );
			resolve( e.target, i, [&]( int id ) {
				const Entity &dest = entities[id];
				if ( !dest.hasOrigin ) return;
				const Point p{ dest.origin.x + offset.x, dest.origin.y + offset.y, dest.origin.z + offset.z };
				for ( const Point &other : landings )
					if ( other.x == p.x && other.y == p.y && other.z == p.z ) return;
				landings.push_back( p );
			} );
		}
		e.effect = EffectKind::Other;
		if ( Solid( e ) || e.type == "trigger_teleport" ) e.effect = EffectKind::Passage;
		else if ( Train( e ) ) e.effect = EffectKind::Departure;
		else if ( e.type == "trigger_hurt" ) e.effect = EffectKind::Hazard;
		if ( e.effect != EffectKind::Other ) goals.push_back( i );
		if ( Wall( e ) ) link( i, Clear, i, Break );
		if ( Door( e ) || e.type == "func_movelinear" ) link( i, Clear, i, Open );
		if ( e.type == "trigger_teleport" ) link( i, Clear, i, Enable );
		if ( Button( e ) ) link( i, Press, i, Unlock );
		if ( Door( e ) && ( e.flags & ( 1024 | 256 ) ) ) link( i, Open, i, Unlock );
		if ( TriggerVolume( e ) ) link( i, Touch, i, Enable );
		if ( e.disabled && e.type == "logic_relay" ) link( i, Trigger, i, Enable );
		if ( e.type == "logic_timer" ) link( i, Timer, i, Enable );
		if ( e.type == "logic_case" )
			for ( int code = Case1; code <= DefaultCase; ++code ) link( i, Signal( code ), i, Choice );
		if ( e.type == "env_entity_maker" )
			resolve( e.maker, i, [&]( int tpl ) {
				if ( entities[tpl].type == "point_template" ) link( tpl, Spawn, i, Spawn );
			} );
		if ( e.type == "point_template" )
			for ( const auto &member : e.members )
				resolve( member, i, [&]( int id ) {
					const Entity &part = entities[id];
					if ( Wall( part ) ) link( id, Break, i, Spawn );
					if ( Button( part ) ) link( id, Press, i, Spawn );
					if ( TriggerVolume( part ) ) link( id, Touch, i, Spawn );
				} );
		if ( Train( e ) )
			resolve( e.target, i, [&]( int id ) { if ( Track( entities[id] ) ) link( id, Pass, i, Move ); } );
		if ( Track( e ) )
		{
			resolve( e.target, i, [&]( int id ) { if ( Track( entities[id] ) ) link( id, Pass, i, Pass ); } );
			resolve( e.alternate, i, [&]( int id ) {
				if ( !Track( entities[id] ) ) return;
				link( id, Pass, i, Pass );
				link( id, Pass, i, Alternate );
			} );
		}
		for ( int j = 0; j < int( e.outputs.size() ); ++j )
		{
			const Output &out = e.outputs[j];
			const Signal event = Event( e, out.event );
			resolve( out.target, i, [&]( int id ) {
				// Retain even opaque script inputs for read-only inspection.
				incoming[id].push_back( { i, j } );
				if ( event != None ) link( id, Effect( entities[id], out ), i, event, out.delay );
			} );
		}
	}

	// Named entities can fan out. Visit a signal once per gate, even on
	// looping tracks and self-triggering relays. Keep all counter contributors.
	std::vector<int> seen( size_t( count ) * Signals * 2, -1 );
	struct State { int key, steps; float delay; int counter; bool conditional; };
	const auto trace = [&]( int goal, Signal transition, bool support ) {
		const EffectKind effect = entities[goal].effect;
		const int root = Key( goal, transition );
		if ( !back.count( root ) ) return;
		const int visit = support ? goal + count : goal;
		std::queue<State> pending;
		pending.push( { root, 0, 0, -1, false } );
		seen[root * 2] = visit;
		while ( !pending.empty() )
		{
			const State at = pending.front();
			pending.pop();
			const int source = at.key / Signals;
			const Signal event = Signal( at.key % Signals );
			Entity &e = entities[source];
			const auto action = [&]( Action kind ) {
				if ( source == goal || e.hammer <= 0 ) return;
				auto &table = support ? supportControls : controls;
				table[goal].push_back( { source, kind, at.steps, at.delay, at.counter, at.conditional } );
				if ( support ) return;
				// Disabling a brush or destroying a prop can be a side objective.
				// Such links need evidence of actual obstruction before firing.
				const Entity &end = entities[goal];
				if ( effect == EffectKind::Passage && kind == Action::Shoot && !at.conditional &&
				     !PhysicsBrush( e ) && at.counter < 0 &&
				     ( Wall( end ) || Door( end ) || end.type == "trigger_teleport" ) ) e.advances = true;
			};
			if ( event == Break && ( e.type == "func_breakable" || PhysicsBrush( e ) ) && !( e.flags & 1 ) && !e.immune )
				action( Action::Shoot );
			if ( event == Touch && ( e.flags & 1 ) ) action( Action::Touch );
			if ( event == Press || ( event == Open && Door( e ) ) )
			{
				// SF_BUTTON_USE_ACTIVATES and SF_DOOR_PUSE use opposite bits.
				if ( e.flags & ( event == Press ? 1024 : 256 ) ) action( Action::Use );
				else if ( e.flags & ( event == Press ? 256 : 1024 ) ) action( Action::Touch );
			}
			const auto it = back.find( at.key );
			if ( it == back.end() ) continue;
			const int counter = event == HitMax || event == HitMin ? source : at.counter;
			for ( const Link &edge : it->second )
			{
				const bool conditional = at.conditional || event == Test || event == Choice ||
					( event == Timer && edge.key == Key( source, Enable ) );
				int &stamp = seen[edge.key * 2 + int( conditional )];
				if ( stamp == visit ) continue;
				stamp = visit;
				pending.push( { edge.key, at.steps + 1, at.delay + edge.delay, counter, conditional } );
			}
		}
	};
	for ( int goal : goals )
	{
		const Entity &e = entities[goal];
		trace( goal, e.effect == EffectKind::Departure ? Move :
		       e.effect == EffectKind::Hazard ? Enable : Clear, false );
		// Only BRUSHSOLID_TOGGLE changes physical support on Enable.
		if ( e.type == "func_brush" && e.solidity == 0 ) trace( goal, Enable, true );
	}
}
}
