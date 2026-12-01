#ifndef AGPB_TRANSPORT_H
#define AGPB_TRANSPORT_H

struct BotEngineContext;
class Vector;

bool AgPB_TransportAnchor( const BotEngineContext &ctx, int waypoint, Vector &anchor );
bool AgPB_TransportAtDeparture( const BotEngineContext &ctx, int waypoint );
bool AgPB_TransportAtArrival( const BotEngineContext &ctx, int waypoint );

#endif
