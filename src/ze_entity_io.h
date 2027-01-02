// Static Source I/O topology. Only live entities can be used to perform an action.
#ifndef _INCLUDE_AGPB_ZE_ENTITY_IO_H_
#define _INCLUDE_AGPB_ZE_ENTITY_IO_H_

#include <string>
#include <unordered_map>
#include <vector>

namespace AgPBIO
{
enum class Action { Shoot, Use, Touch };
enum class EffectKind { Other, Passage, Departure, Hazard };

struct Control
{
	int source;                 // BSP entity index, never an edict index.
	Action action;
	int steps;
	float delay;                // Explicit I/O delays, excluding travel and animation.
	int counter;                // Nearest counter on this route, or -1.
	bool conditional;           // Depends on a runtime choice we cannot observe.
};

struct Output
{
	std::string event, target, input, argument;
	float delay;
};

struct Point
{
	float x = 0, y = 0, z = 0;
};

struct Entity
{
	Point origin;
	bool hasOrigin = false;
	std::string landmark, parent;
	std::string type, name, target, alternate, maker, filter;
	std::vector<std::string> members;
	std::unordered_map<int, std::string> cases;
	std::vector<Output> outputs;
	EffectKind effect = EffectKind::Other;
	int hammer = 0, flags = 0, team = 0, solidity = 0;
	float minimum = 0, maximum = 0, initial = 0;
	bool immune = false, inverted = false, disabled = false, advances = false;
	bool Allows( int playerTeam ) const;
	void Read( std::string key, std::string value );
};

// A delivery zone accepts a named physical child of a carried weapon.
// The zone's OnTrigger removes the pending failure check.
struct Delivery
{
	int weapon, payload, zone, failure;
};

struct Shortcut { int source, destination; };

struct ButtonGroup
{
	int witness, failure;
	std::vector<int> buttons;
};

struct Input
{
	int source;
	int output;
};

class Graph
{
public:
	std::vector<Entity> entities;
	std::vector<Delivery> deliveries;
	std::vector<ButtonGroup> buttonGroups;
	std::vector<Shortcut> shortcuts;
	std::vector<std::vector<Input>> incoming;
	void Build();
	// Potential player teleports include delayed, initially disabled catch-up triggers.
	bool NearZombieLanding( float x, float y, float z ) const;
	int ByHammer( int hammer ) const;
	const std::vector<Control> &Controls( int goal ) const;
	// A train touching the walk hull does not mean the bot should dispatch it.
	const std::vector<Control> &PassageControls( int goal ) const;
	int TimedDoorTrigger( int goal, int team ) const;
	// Enabling a missing floor is the opposite of clearing a solid obstruction.
	const std::vector<Control> &SupportControls( int goal ) const;

private:
	std::vector<Point> landings;
	std::unordered_map<int, int> ids;
	std::unordered_map<int, std::vector<Control>> controls, supportControls;
};
}
#endif
