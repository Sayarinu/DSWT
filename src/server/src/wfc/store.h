#pragma once

#include "wire.h"

#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace dswt::server::wfc {
struct Ticket {
  std::string token, challenge, profile;
};
struct Identity {
  std::string user, profile, challenge;
};

inline constexpr int kMaxBuddies = 64, kMaxPendingRequests = 32;
struct BuddyNotice {
  std::string peer, signature, reason;
  bool authorised;
};
struct Roster {
  std::set<std::string> buddies;
  std::vector<BuddyNotice> notices;
};

class Store {
public:
  Store(std::string database, unsigned login_seconds) : database_(std::move(database)), login_seconds_(login_seconds) {}
  void Create(const std::string &nas_id, const std::string &password) const;
  std::string ServiceToken(const std::string &nas_id, const std::string &password, const std::string &address,
                           const std::string &game, bool validation) const;
  Ticket Issue(const std::string &nas_id, const std::string &password, const std::string &save,
               const std::string &game) const;
  Identity Redeem(const std::string &token, const std::string &client, const std::string &server,
                  const std::string &response, Generation generation, const std::string &address) const;
  void RecordNasLogin(const std::string &profile, const std::string &address, const std::string &game) const;
  void RefreshLogin(const std::string &profile, const std::string &address) const;
  void Expire() const;
  std::string Lastname(const std::string &profile, Generation generation) const;
  void Update(const std::string &profile, const std::string &lastname) const;

  Roster GetRoster(const std::string &profile) const;
  std::optional<BuddyNotice> Request(const std::string &from, const std::string &to, const std::string &reason) const;
  bool Authorise(const std::string &from, const std::string &to, const std::string &signature) const;
  void RemoveBuddy(const std::string &from, const std::string &to) const;
  void Delivered(const std::string &requester, const BuddyNotice &notice) const;
  std::string Search(Generation generation, const std::string &lastname, int skip) const;

private:
  std::string database_;
  unsigned login_seconds_;
};
} // namespace dswt::server::wfc
