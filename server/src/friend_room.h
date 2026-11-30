#pragma once

#include "postgres.h"
#include "trade.pb.h"
#include "dswt/server/legality_client.h"

namespace dswt::server::detail {

std::uint64_t FriendCounter(Database &database, const std::string &owner);
bool FriendReplay(Database &database, const v1::FriendRequest &request, v1::FriendReply &reply);
v1::ResultCode RoomCommand(Database &database, const v1::FriendRequest &request,
                           const LegalityDecision &legality, v1::FriendReply &reply);
bool CanConfirm(Database &database, const v1::SubmitRequest &request, std::uint32_t destinations);
void BindConfirmation(Database &database, const v1::SubmitRequest &request, const std::string &trade);

} // namespace dswt::server::detail
