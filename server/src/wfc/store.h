#pragma once

#include <string>
#include <utility>

namespace dswt::server::wfc {
struct Ticket {
  std::string token, challenge;
};
struct Identity {
  std::string user, profile, challenge;
};

class Store {
public:
  explicit Store(std::string database) : database_(std::move(database)) {}
  void Create(const std::string &nas_id, const std::string &password) const;
  void CheckUser(const std::string &nas_id, const std::string &password) const;
  Ticket Issue(const std::string &nas_id, const std::string &password, const std::string &save) const;
  Identity Redeem(const std::string &token, const std::string &client, const std::string &server,
                  const std::string &response) const;
  void Expire() const;
  std::string Lastname(const std::string &profile) const;
  void Update(const std::string &profile, const std::string &lastname) const;

private:
  std::string database_;
};
} // namespace dswt::server::wfc
