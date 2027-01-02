// Compile with src/ze_entity_io.cpp. No engine, bot, map or SDK required.
#include "../src/ze_entity_io.h"
#include <cassert>
#include <cmath>
#include <cstdio>

using namespace AgPBIO;

static int Add( Graph &g, const char *type, const char *name, int flags = 0 )
{
	const int id = int( g.entities.size() );
	g.entities.emplace_back();
	Entity &e = g.entities.back();
	e.Read( "classname", type );
	e.Read( "targetname", name );
	e.hammer = 1000 + id;
	e.flags = flags;
	return id;
}

static const Control *Find( const Graph &g, int goal, int source )
{
	for ( const auto &c : g.Controls( goal ) ) if ( c.source == source ) return &c;
	return nullptr;
}

static void TestRelay()
{
	Graph g;
	const int source = Add( g, "func_breakable", "high" );
	const int disabled = Add( g, "func_breakable", "wall", 1 );
	const int wrong = Add( g, "func_breakable", "other" );
	const int relay = Add( g, "logic_relay", "hub" );
	const int gate = Add( g, "func_door", "pair_a" );
	const int second = Add( g, "func_door", "pair_a" );
	const int team = Add( g, "filter_activator_team", "humans" );
	auto &e = g.entities;
	e[team].Read( "filterteam", "3" );
	e[source].Read( "damagefilter", "Humans" );
	e[source].Read( "OnBreak", "HUB,Trigger,,2,1" );
	e[source].Read( "OnBreak", "missing,Open,,0,-1" );
	e[disabled].Read( "OnBreak", "hub,Trigger,,0,1" );
	e[wrong].Read( "OnBreak", "hub,Disable,,0,1" );
	e[wrong].Read( "OnBreak", "hub,FireUser2,,0,-1" );
	e[relay].Read( "OnTrigger", "!self,Trigger,,1,-1" );
	e[relay].Read( "OnTrigger", "!self,FireUser1,,0,1" );
	e[relay].Read( "OnUser1", "pair_*\x1bOpen\x1b" "x,y\x1b" "3\x1b" "1" );
	g.Build();
	assert( g.ByHammer( e[source].hammer ) == source && g.ByHammer( -1 ) == -1 );
	assert( e[source].Allows( 3 ) && !e[source].Allows( 2 ) );
	assert( e[source].advances && !e[disabled].advances && !e[wrong].advances );
	assert( g.Controls( gate ).size() == 1 && g.Controls( second ).size() == 1 );
	const auto *control = Find( g, gate, source );
	assert( control && control->action == Action::Shoot && control->delay == 5 );
	assert( g.incoming[gate].size() == 1 && g.incoming[relay].size() == 6 );
	e[team].Read( "Negated", "Disallow entities that match criteria" );
	g.Build();
	assert( !e[source].Allows( 3 ) && e[source].Allows( 2 ) );
	e[source].Read( "damagefilter", "missing" );
	e[source].Read( "material", "7" );
	g.Build();
	assert( !e[source].Allows( 3 ) && !e[source].advances && g.Controls( gate ).empty() );
}

static void TestCount()
{
	Graph g;
	const int gate = Add( g, "func_door", "gate" );
	const int count = Add( g, "math_counter", "collect" );
	g.entities[count].Read( "max", "3" );
	g.entities[count].Read( "OnHitMax", "gate,Open,,35,1" );
	const int first = Add( g, "func_button", "switch", 1024 );
	g.entities[first].Read( "OnIn", "collect,Add,1,0.02,1" );
	const int second = Add( g, "func_button", "switch", 1024 );
	g.entities[second].Read( "OnPressed", "collect,Add,1,0.02,1" );
	const int third = Add( g, "func_door", "pad", 1024 );
	g.entities[third].Read( "OnFullyOpen", "collect,Add,1,0.02,1" );
	const int release = Add( g, "func_button", "reset", 1024 );
	g.entities[release].Read( "OnPressed", "collect,Subtract,1,0,-1" );
	g.entities[release].Read( "OnOut", "collect,Add,1,0,-1" );
	g.Build();
	assert( g.Controls( gate ).size() == 3 && !Find( g, gate, release ) );
	assert( Find( g, gate, third )->action == Action::Touch );
	for ( int id : { first, second } )
	{
		const Control *c = Find( g, gate, id );
		assert( c && c->action == Action::Use && c->counter == count );
		assert( std::abs( c->delay - 35.02f ) < 0.001f );
	}
}

static void TestTrack()
{
	Graph g;
	const int gate = Add( g, "trigger_teleport", "exit" );
	const int track = Add( g, "path_track", "loop" );
	const int end = Add( g, "path_track", "end" );
	const int train = Add( g, "func_tracktrain", "car" );
	const int lamp = Add( g, "func_breakable", "bulb" );
	const int stop = Add( g, "func_breakable", "stop" );
	const int maker = Add( g, "env_entity_maker", "make" );
	const int tpl = Add( g, "point_template", "group" );
	const int area = Add( g, "trigger_once", "start", 1 );
	auto &e = g.entities;
	e[track].Read( "target", "loop" );
	e[track].Read( "altpath", "end" );
	e[end].Read( "OnPass", "exit,Enable,,8,1" );
	e[train].Read( "target", "Loop" );
	e[lamp].Read( "OnBreak", "car,StartForward,,14,1" );
	e[stop].Read( "OnBreak", "car,Stop,,0,1" );
	e[maker].Read( "EntityTemplate", "group" );
	e[tpl].Read( "Template02", "bulb" );
	e[area].Read( "OnStartTouch", "make,ForceSpawn,,1,1" );
	g.Build();
	assert( e[lamp].advances && !e[stop].advances );
	assert( Find( g, gate, lamp )->delay == 22 );
	assert( Find( g, gate, area )->action == Action::Touch && Find( g, gate, area )->delay == 23 );
}

static void TestDepartureAndHazard()
{
	Graph g;
	const int dock = Add( g, "trigger_once", "dock", 1 );
	const int vessel = Add( g, "func_tracktrain", "boat" );
	const int stop = Add( g, "path_track", "pickup" );
	const int station = Add( g, "trigger_multiple", "radio", 1 );
	const int hazard = Add( g, "trigger_hurt", "blast" );
	const int finish = Add( g, "trigger_once", "exit", 1 );
	const int stopOnly = Add( g, "func_button", "brake", 1024 );
	const int hazardOnly = Add( g, "func_breakable", "trap" );
	const int passage = Add( g, "func_door", "gate" );
	auto &e = g.entities;
	e[dock].Read( "OnStartTouch", "boat,StartForward,,11,1" );
	e[vessel].Read( "target", "pickup" );
	e[stop].Read( "OnPass", "boat,Stop,,0,1" );
	e[stop].Read( "OnPass", "boat,StartForward,,15,1" );
	e[station].Read( "OnStartTouch", "gate,Open,,52,1" );
	e[stopOnly].Read( "OnPressed", "boat,Stop,,0,1" );
	e[stopOnly].Read( "OnPressed", "blast,Disable,,0,1" );
	e[finish].Read( "OnStartTouch", "blast,Enable,,15,1" );
	e[hazardOnly].Read( "OnBreak", "blast,Enable,,0,1" );
	g.Build();
	assert( e[vessel].effect == EffectKind::Departure && g.Controls( vessel ).size() == 1 );
	const auto *start = Find( g, vessel, dock );
	assert( start && start->action == Action::Touch && start->delay == 11 );
	assert( e[hazard].effect == EffectKind::Hazard && g.Controls( hazard ).size() == 2 );
	assert( Find( g, hazard, finish ) && Find( g, hazard, finish )->delay == 15 );
	assert( !Find( g, hazard, stopOnly ) && !e[hazardOnly].advances );
	assert( g.PassageControls( vessel ).empty() && g.PassageControls( hazard ).empty() );
	assert( g.PassageControls( passage ).size() == 1 && g.PassageControls( -1 ).empty() );
}

static void TestBranches()
{
	Graph g;
	const int gate = Add( g, "func_door", "gate" );
	const int pick = Add( g, "logic_case", "pick" );
	const int good = Add( g, "func_button", "a", 1024 );
	const int wrong = Add( g, "func_breakable", "b" );
	const int random = Add( g, "func_breakable", "c" );
	const int script = Add( g, "func_breakable", "d" );
	auto &e = g.entities;
	e[pick].Read( "Case01", "one" );
	e[pick].Read( "OnCase01", "gate,Open,,0,1" );
	e[good].Read( "OnPressed", "pick,InValue,one,0,1" );
	e[wrong].Read( "OnBreak", "pick,InValue,two,0,1" );
	e[random].Read( "OnBreak", "pick,PickRandom,,0,1" );
	e[script].Read( "OnBreak", "gate,RunScriptCode,Open(),0,1" );
	g.Build();
	assert( Find( g, gate, good ) && !Find( g, gate, good )->conditional );
	assert( Find( g, gate, random )->conditional && !e[random].advances );
	assert( !Find( g, gate, wrong ) && !Find( g, gate, script ) );
	assert( g.incoming[gate].size() == 2 );
}

static void TestLandings()
{
	Graph g;
	const int humans = Add( g, "filter_activator_team", "human" );
	const int zombies = Add( g, "filter_activator_team", "zombie" );
	const int ct = Add( g, "trigger_teleport", "entry", 1 );
	const int t = Add( g, "trigger_teleport", "catchup", 1 );
	const int both = Add( g, "trigger_teleport", "afk", 1 );
	const int prop = Add( g, "trigger_teleport", "props", 8 );
	const int dest = Add( g, "info_teleport_destination", "exit" );
	const int low = Add( g, "info_teleport_destination", "below" );
	const int anchor = Add( g, "info_landmark", "anchor" );
	const int npc = Add( g, "info_target", "npc" );
	auto &e = g.entities;
	e[humans].Read( "filterteam", "3" );
	e[zombies].Read( "filterteam", "2" );
	e[ct].Read( "filtername", "human" );
	e[ct].Read( "target", "exit" );
	e[t].Read( "filtername", "zombie" );
	e[t].Read( "target", "below" );
	e[t].Read( "StartDisabled", "1" );
	e[both].Read( "target", "below" );
	e[both].Read( "origin", "1200 400 24" );
	e[both].Read( "landmark", "anchor" );
	e[prop].Read( "target", "npc" );
	e[dest].Read( "origin", "10 -100 0" );
	e[low].Read( "origin", "10 -100 -800" );
	e[anchor].Read( "origin", "200 400 24" );
	e[npc].Read( "origin", "2048 0 0" );
	g.Build();
	assert( g.NearZombieLanding( 10, -100, -808 ) );
	assert( g.NearZombieLanding( 1010, -100, -808 ) );
	assert( !g.NearZombieLanding( 10, -100, 0 ) );
	assert( !g.NearZombieLanding( 2048, 0, 0 ) );
	assert( !g.NearZombieLanding( 10, -613, -800 ) );
	e[low].Read( "origin", "broken" );
	g.Build();
	assert( !g.NearZombieLanding( 10, -100, -808 ) );
	assert( !g.NearZombieLanding( 0, 0, 0 ) );
}

static void TestMissingFloor()
{
	Graph g;
	const int wall = Add( g, "func_breakable", "switch" );
	const int relay = Add( g, "logic_relay", "extend" );
	const int floor = Add( g, "func_brush", "deck" );
	const int visual = Add( g, "func_brush", "preview" );
	const int fixed = Add( g, "func_brush", "fixed" );
	const int retract = Add( g, "func_breakable", "retract" );
	auto &e = g.entities;
	e[floor].Read( "StartDisabled", "1" );
	e[visual].Read( "Solidity", "1" );
	e[fixed].Read( "Solidity", "2" );
	e[wall].Read( "OnBreak", "extend,Trigger,,1,1" );
	e[relay].Read( "OnTrigger", "deck,Enable,,3,1" );
	e[relay].Read( "OnTrigger", "preview,Enable,,0,1" );
	e[relay].Read( "OnTrigger", "fixed,Enable,,0,1" );
	e[retract].Read( "OnBreak", "deck,Disable,,0,1" );
	g.Build();
	const auto &controls = g.SupportControls( floor );
	assert( controls.size() == 1 && controls.front().source == wall );
	assert( controls.front().action == Action::Shoot && controls.front().delay == 4 );
	assert( g.SupportControls( visual ).empty() && g.SupportControls( fixed ).empty() );
	assert( Find( g, floor, retract ) && !Find( g, floor, wall ) && !e[wall].advances );
	e[wall].outputs.clear();
	g.Build();
	assert( g.SupportControls( floor ).empty() );
}

static void TestTimedDoor()
{
	Graph g;
	const int a = Add( g, "func_door_rotating", "leaf" );
	const int b = Add( g, "func_door_rotating", "leaf", 2 );
	const int touch = Add( g, "trigger_once", "zone", 1 );
	auto &zone = g.entities[touch];
	zone.Read( "OnStartTouch", "leaf\x1bOpen\x1b\x1b" "30\x1b" "1" );
	g.Build();
	assert( g.TimedDoorTrigger( a, 3 ) == touch && g.TimedDoorTrigger( b, 3 ) == touch );
	assert( g.TimedDoorTrigger( -1, 3 ) < 0 );
	zone.outputs.front().delay = 0;
	g.Build();
	assert( g.TimedDoorTrigger( a, 3 ) < 0 );
	zone.outputs.front().delay = 30;
	zone.outputs.front().input = "kill";
	g.Build();
	assert( g.TimedDoorTrigger( a, 3 ) < 0 );
	zone.outputs.front().input = "open";
	const int button = Add( g, "func_button", "unlock", 1024 );
	g.entities[button].Read( "OnPressed", "leaf,Open,,2,1" );
	g.Build();
	assert( g.TimedDoorTrigger( a, 3 ) < 0 );
}

static void TestButtonGroup()
{
	Graph g;
	const int a = Add( g, "func_button", "panels", 3073 );
	const int b = Add( g, "func_button", "panels", 3073 );
	const int relay = Add( g, "logic_relay", "start" );
	const int witness = Add( g, "func_breakable", "fence" );
	const int sum = Add( g, "math_counter", "total" );
	const int check = Add( g, "trigger_once", "failure", 1 );
	Add( g, "trigger_hurt", "danger" );
	auto &e = g.entities;
	for ( int i : { a, b } )
	{
		e[i].Read( "origin", "8 16 32" );
		e[i].Read( "OnPressed", "total,Add,1,0,1" );
		e[i].Read( "OnPressed", "!self,Lock,,0,1" );
	}
	e[relay].Read( "OnTrigger", "panels,Unlock,,1,1" );
	e[relay].Read( "OnTrigger", "fence,Break,,1,1" );
	e[sum].Read( "max", "2" );
	e[sum].Read( "OnHitMax", "failure,Kill,,0,1" );
	e[check].Read( "StartDisabled", "1" );
	e[check].Read( "OnStartTouch", "danger,Enable,,2,1" );
	g.Build();
	assert( g.buttonGroups.size() == 1 && g.buttonGroups[0].witness == witness &&
	        g.buttonGroups[0].failure == check && g.buttonGroups[0].buttons.size() == 2 );
	e[sum].Read( "max", "3" ); g.Build();
	assert( g.buttonGroups.empty() );
	e[sum].Read( "max", "2" );
	e[relay].outputs.back().delay = 0; g.Build();
	assert( g.buttonGroups.empty() );
	e[relay].outputs.back().delay = 1;
	e[b].outputs.pop_back(); g.Build();
	assert( g.buttonGroups.empty() );
}

static void TestReturnPortal()
{
	Graph g;
	const int portal = Add( g, "trigger_teleport", "return", 1 );
	const int landing = Add( g, "info_teleport_destination", "inside" );
	const int team = Add( g, "filter_activator_team", "humans" );
	auto &e = g.entities;
	e[team].Read( "filterteam", "3" );
	e[portal].Read( "filtername", "humans" );
	e[portal].Read( "origin", "256 128 64" );
	e[portal].Read( "target", "inside" );
	e[portal].Read( "StartDisabled", "1" );
	e[landing].Read( "origin", "6400 512 56" );
	g.Build();
	assert( g.shortcuts.size() == 1 && g.shortcuts[0].source == portal &&
	        g.shortcuts[0].destination == landing );
	e[team].inverted = true; g.Build();
	assert( g.shortcuts.empty() );
	e[team].inverted = false;
	e[portal].landmark = "reference"; g.Build();
	assert( g.shortcuts.empty() );
	e[portal].landmark.clear();
	Add( g, "info_teleport_destination", "inside" );
	g.Build();
	assert( g.shortcuts.empty() );
}

static void TestDelivery()
{
	Graph g;
	const int item = Add( g, "weapon_elite", "handle" );
	const int model = Add( g, "prop_dynamic", "model" );
	const int payload = Add( g, "func_physbox", "payload" );
	const int filter = Add( g, "filter_activator_name", "receiver" );
	const int zone = Add( g, "trigger_once", "drop", 8 );
	const int check = Add( g, "trigger_once", "missed", 1 );
	Add( g, "trigger_hurt", "damage" );
	auto &e = g.entities;
	e[item].Read( "origin", "0 0 32" );
	e[model].Read( "parentname", "handle" );
	e[payload].Read( "parentname", "model" );
	e[filter].Read( "filtername", "payload" );
	e[zone].Read( "filtername", "receiver" );
	e[zone].Read( "origin", "100 200 24" );
	e[zone].Read( "OnTrigger", "missed,Kill,,0,1" );
	e[check].Read( "StartDisabled", "1" );
	e[check].Read( "OnStartTouch", "damage,Enable,,2.5,1" );
	g.Build();
	assert( g.deliveries.size() == 1 && g.deliveries.front().weapon == item &&
	        g.deliveries.front().zone == zone && g.deliveries.front().payload == payload &&
	        g.deliveries.front().failure == check );
	e[model].parent = "model";
	g.Build();
	assert( g.deliveries.empty() );
	e[model].parent = "handle";
	e[filter].inverted = true;
	g.Build();
	assert( g.deliveries.empty() );
	e[filter].inverted = false;
	Add( g, "weapon_elite", "handle" );
	g.Build();
	assert( g.deliveries.empty() );
}

int main()
{
	TestDelivery();
	TestReturnPortal();
	TestButtonGroup();
	TestTimedDoor();
	TestMissingFloor();
	TestLandings();
	TestRelay();
	TestCount();
	TestTrack();
	TestDepartureAndHazard();
	TestBranches();
	std::puts( "ZE entity I/O tests passed" );
}
