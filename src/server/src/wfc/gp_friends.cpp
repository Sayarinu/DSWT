#include "gp_connection.h"

namespace dswt::server::wfc {
Task GpConnection::RosterCommand(const Command &cmd, const std::string &login) {
  co_await state_.roster_turn.async_receive(use_awaitable);
  try {
    if (!closed_) {
      if (cmd.name == "login") {
        auto roster = co_await state_.Database([&] { return state_.store.GetRoster(session_.Profile()); });
        Activate(std::move(roster), login);
      } else {
        co_await Edit(cmd);
      }
    }
  } catch (...) {
    state_.roster_turn.try_send(boost::system::error_code{}, true);
    throw;
  }
  state_.roster_turn.try_send(boost::system::error_code{}, true);
}

void GpConnection::Activate(Roster roster, const std::string &login) {
  profile_ = session_.Profile();
  auto older = state_.Find(profile_);
  state_.sessions[profile_] = shared_from_this();
  if (older) older->Close();
  state_.online = state_.sessions.size();
  ++state_.success;
  buddies_ = std::move(roster.buddies);
  Push(login);
  if (session_.Family() == Generation::V) Push(BuddyList(buddies_));
  for (const auto &notice : roster.notices) Notice(notice);
  for (const auto &id : buddies_) {
    const auto peer = state_.Find(id);
    if (peer || session_.Family() == Generation::IV) BuddyStatus(id, peer ? peer->status_ : kOffline);
  }
  Publish(status_);
  asio::co_spawn(stream_.get_executor(), Keepalive(shared_from_this()), asio::detached);
}

void GpConnection::Notice(const BuddyNotice &notice, bool new_buddy) {
  if (notice.authorised && new_buddy && session_.Family() == Generation::V) {
    awaiting_profile_[notice.peer] = notice;
    Push(NoticeFrame(session_.Family(), notice));
    return;
  }
  Push(NoticeFrame(session_.Family(), notice), notice.authorised ? std::optional(notice) : std::nullopt);
}

void GpConnection::ProfileReply(const std::string &id, const std::string &reply) {
  auto pending = awaiting_profile_.extract(id);
  if (pending.empty()) {
    Push(reply);
    return;
  }
  // The client queues its profile callback before the following buddy status callback.
  Push(reply, std::move(pending.mapped()));
  auto peer = state_.Find(id);
  BuddyStatus(id, peer ? peer->status_ : kOffline);
}

void GpConnection::BuddyStatus(const std::string &id, const std::string &status) {
  if (!awaiting_profile_.contains(id)) Push(BuddyFrame(kBuddyStatus, id, status));
}

Task GpConnection::Edit(const Command &cmd) {
  const auto &fields = cmd.fields;
  if (!cmd.value.empty()) throw Rejected(Failure::Malformed);
  if (cmd.name == "addbuddy") {
    const auto &id = PeerId(fields, "newprofileid"), &reason = Require(fields, "reason");
    if (reason.size() > kReasonLimit || reason.find("|signed|") != reason.npos) throw Rejected(Failure::Malformed);
    auto notice = co_await state_.Database([&] { return state_.store.Request(profile_, id, reason); });
    if (notice) {
      ++state_.requests;
      if (auto target = state_.Find(id)) target->Notice(*notice);
    }
  } else if (cmd.name == "authadd") {
    const auto &id = PeerId(fields, "fromprofileid"), &signature = Require(fields, "sig");
    if (signature.size() != kSignatureLength) throw Rejected(Failure::Malformed);
    if (!co_await state_.Database([&] { return state_.store.Authorise(id, profile_, signature); })) co_return;
    ++state_.authorisations;
    const bool added = buddies_.insert(id).second;
    auto requester = state_.Find(id);
    if (requester) {
      const bool new_buddy = requester->buddies_.insert(profile_).second;
      requester->Notice({profile_, signature, "", true}, new_buddy);
      if (new_buddy) requester->BuddyStatus(profile_, closed_ ? kOffline : status_);
    }
    if (added) BuddyStatus(id, requester ? requester->status_ : kOffline);
  } else {
    const auto &id = PeerId(fields, "delprofileid");
    co_await state_.Database([&] { state_.store.RemoveBuddy(profile_, id); });
    buddies_.erase(id);
    awaiting_profile_.erase(id);
    if (auto peer = state_.Find(id); peer && peer->buddies_.erase(profile_)) {
      peer->awaiting_profile_.erase(profile_);
      peer->Push(BuddyFrame(kBuddyStatus, profile_, kOffline));
      if (peer->session_.Family() == Generation::V) peer->Push(BuddyFrame(kBuddyRevoked, profile_, ""));
    }
  }
}

void GpConnection::Publish(const std::string &status) {
  for (const auto &id : buddies_)
    if (auto peer = state_.Find(id)) peer->BuddyStatus(profile_, status);
}

void GpConnection::Route(const Command &cmd) {
  if (cmd.name == "status") {
    auto status = StatusMessage(cmd);
    if (status != status_) {
      status_ = std::move(status);
      ++state_.statuses;
      Publish(status_);
    }
    return;
  }
  ValidateRoutedMessage(cmd, session_.Family());
  const auto &id = PeerId(cmd.fields, "t");
  if (!buddies_.contains(id)) throw Rejected(Failure::Buddy);
  if (auto target = state_.Find(id);
      target && target->Push(BuddyFrame(cmd.value, profile_, Require(cmd.fields, "msg"))))
    ++state_.forwarded;
}
} // namespace dswt::server::wfc
