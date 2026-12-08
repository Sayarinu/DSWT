#pragma once

#include "dswt/server/legality_client.h"

#include <string>

// The matcher's view of the queue, shared with the ledger metrics so an alert
// waits only for offers the matcher could pair.
namespace dswt::server::detail {

// Queued offers (o) of identities that can still record events (i), with the
// games able to hold each Pokémon (d.destinations) and the owner's variant (v).
// Only offers whose names passed the current screening rule can be paired; the
// backend screens older offers, and returns refused ones to their owners.
inline const std::string kQueued =
    "dswt.offers o JOIN dswt.save_identities i USING(save_id) "
    "JOIN dswt.identity_variants v USING(save_id) JOIN dswt.offer_destinations d USING(trade_id) "
    "JOIN dswt.offer_preferences c USING(trade_id) "
    "LEFT JOIN dswt.friend_offers f USING(trade_id) LEFT JOIN dswt.friend_rooms r ON r.code=f.code "
    "WHERE (f.code IS NULL OR (r.sealed AND NOT r.closed)) AND o.state=1 AND i.event_highwater<18446744073709551615 "
    "AND EXISTS (SELECT 1 FROM dswt.offer_screenings s WHERE s.trade_id=o.trade_id AND s.rule=" +
    std::to_string(kNameRule) + " AND NOT s.refused) "
    "AND NOT EXISTS (SELECT 1 FROM dswt.offer_screenings s WHERE s.trade_id=o.trade_id AND s.refused) ";
// The destination bit of v's game family: DP 1, Pt 2, HGSS 4, BW 8, B2W2 16.
// Legacy code 1 is Platinum; structured codes carry family 1-5 in their top byte.
// An offer's set lies within its owner's generation, so Gen IV and Gen V never pair.
inline const std::string kGame = "(1<<((CASE WHEN v.variant=1 THEN 2 ELSE v.variant>>24 END)::integer-1))";
inline const std::string kCandidates =
    "(SELECT o.trade_id,o.save_id,o.last_event,d.destinations,c.allow_custom,c.requires_custom,f.code," + kGame +
    " AS game FROM " + kQueued + ")";
// Two candidates a and b are compatible when they belong to different owners in
// the same room, each owner's game can hold the other's Pokémon, and their
// custom choices agree.
inline const std::string kCompatiblePair =
    "a.save_id<b.save_id AND a.code IS NOT DISTINCT FROM b.code "
    "AND a.destinations&b.game<>0 AND b.destinations&a.game<>0 "
    "AND dswt.custom_match(a.allow_custom,a.requires_custom,b.allow_custom,b.requires_custom)";

} // namespace dswt::server::detail
