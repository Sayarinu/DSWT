#include "dswt/server/config.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdlib>
#include <optional>
#include <stdexcept>
#include <string>

namespace dswt::server {
namespace {

class ConfigTest : public testing::Test {
protected:
  void SetUp() override {
    for (std::size_t i = 0; i < names_.size(); ++i) {
      if (const char *value = std::getenv(names_[i])) {
        saved_[i] = value;
      }
    }
    for (const char *name : names_) {
      ASSERT_EQ(unsetenv(name), 0);
    }
  }

  void TearDown() override {
    for (std::size_t i = 0; i < names_.size(); ++i) {
      if (saved_[i]) {
        EXPECT_EQ(setenv(names_[i], saved_[i]->c_str(), 1), 0);
      } else {
        EXPECT_EQ(unsetenv(names_[i]), 0);
      }
    }
  }

  void Set(const char *name, const char *value) {
    ASSERT_EQ(setenv(name, value, 1), 0);
  }

private:
  const std::array<const char *, 35> names_{"WT_WFC_MESSAGES_PER_SECOND", "WT_WFC_GPSP_PORT", "WT_WFC_GPSP_CONNECTIONS", "WT_WFC_DOMAIN", "WT_WFC_HTTP_ADDRESS", "WT_WFC_NAS_CONNECTIONS","WT_WFC_GP_CONNECTIONS",
      "WT_WFC_KEEPALIVE_MS","WT_WFC_GTS_LOGIN_SECONDS","WT_WFC_PROXY_PEERS","WT_WFC_PROXY_V1","WT_WFC_ADDRESS", "WT_WFC_SERVICE_HOST", "WT_WFC_NAS_PORT",
      "WT_WFC_GP_PORT", "WT_WFC_CONNECTIONS", "WT_WFC_LOGINS_PER_SECOND", "WT_ENROLLMENTS_PER_HOUR", "WT_ENROLLMENTS_PER_NETWORK", "WT_SUBMISSION_WORKERS", "WT_HTTP_ADDRESS", "WT_HTTP_PORT", "WT_GRPC_ADDRESS", "WT_GRPC_TARGET",
      "WT_TRADE_TARGET", "WT_TLS_CERTIFICATE", "WT_TLS_PRIVATE_KEY", "WT_BACKEND_ADDRESS", "DSWT_DATABASE_URL",
      "WT_LEGALITY_TARGET", "WT_LEGALITY_POLICY", "WT_METRICS_PORT", "WT_VALIDATOR_WORKERS", "WT_GTS_PORT", "WT_GTS_CHALLENGE_KEY"};
  std::array<std::optional<std::string>, 35> saved_;
};

TEST_F(ConfigTest, GtsDefaultsAndOverrides) {
  const auto defaults = LoadGtsConfig();
  EXPECT_EQ(defaults.port, kDefaultGtsPort);
  EXPECT_EQ(defaults.host, "gamestats2.gs.dswt.sayarin.xyz");
  EXPECT_TRUE(defaults.challenge_key.empty());
  Set("WT_GTS_PORT", "18082");
  Set("WT_WFC_DOMAIN", "example.test");
  Set("WT_TRADE_TARGET", "127.0.0.1:1234");
  auto config = LoadGtsConfig();
  EXPECT_EQ(config.port, 18082);
  EXPECT_EQ(config.host, "gamestats2.gs.example.test");
  EXPECT_EQ(config.target, "127.0.0.1:1234");
  Set("WT_GTS_PORT", "65536");
  EXPECT_THROW(LoadGtsConfig(), std::invalid_argument);
  Set("WT_GTS_PORT", "0");
  Set("WT_TRADE_TARGET", "0.0.0.0:1234");
  EXPECT_THROW(LoadGtsConfig(), std::invalid_argument);
}

TEST_F(ConfigTest, EnrollmentLimitsHaveBoundedOverrides) {
  EXPECT_EQ(LoadServerConfig().enrollments_per_hour, kDefaultEnrollmentsPerHour);
  EXPECT_EQ(LoadServerConfig().enrollments_per_network, kDefaultEnrollmentsPerNetwork);
  Set("WT_ENROLLMENTS_PER_HOUR", "5000");
  Set("WT_ENROLLMENTS_PER_NETWORK", "6");
  EXPECT_EQ(LoadServerConfig().enrollments_per_hour, 5000u);
  EXPECT_EQ(LoadServerConfig().enrollments_per_network, 6u);
  for (const char *name : {"WT_ENROLLMENTS_PER_HOUR", "WT_ENROLLMENTS_PER_NETWORK"}) {
    for (const char *value : {"0", "x", "", "1000001", "10x"}) {
      Set(name, value);
      EXPECT_THROW(LoadServerConfig(), std::invalid_argument) << name << "=" << value;
    }
    Set(name, "1");
  }
}

TEST_F(ConfigTest, WfcDefaultsToPrivateListenersWithBoundedOverrides) {
  EXPECT_THROW(LoadWfcConfig(), std::invalid_argument);
  Set("DSWT_DATABASE_URL", "dbname=test");
  const auto cfg = LoadWfcConfig();
  EXPECT_EQ(cfg.address, "127.0.0.1");
  EXPECT_EQ(cfg.http_address, "127.0.0.1");
  EXPECT_EQ(cfg.domain, "dswt.sayarin.xyz");
  EXPECT_EQ(cfg.service_host, "nas.dswt.sayarin.xyz");
  EXPECT_EQ(cfg.nas_port, 8081);
  EXPECT_EQ(cfg.gp_port, 29900);
  EXPECT_EQ(cfg.gpsp_port, 29901);
  Set("WT_WFC_GPSP_CONNECTIONS", "2");
  EXPECT_EQ(LoadWfcConfig().gpsp_connections, 2u);
  Set("WT_WFC_MESSAGES_PER_SECOND", "129");
  EXPECT_THROW(LoadWfcConfig(), std::invalid_argument);
  Set("WT_WFC_MESSAGES_PER_SECOND", "1");
  EXPECT_EQ(LoadWfcConfig().message_rate, 1u);
  EXPECT_EQ(cfg.keepalive_ms, 60000u);
  EXPECT_EQ(cfg.gts_login_seconds, 3600u);
  EXPECT_FALSE(cfg.proxy_v1);
  Set("WT_WFC_NAS_CONNECTIONS", "1");
  Set("WT_WFC_GP_CONNECTIONS", "3");
  EXPECT_EQ(LoadWfcConfig().nas_connections, 1u);
  EXPECT_EQ(LoadWfcConfig().gp_connections, 3u);
  Set("WT_WFC_PROXY_V1", "yes");
  EXPECT_THROW(LoadWfcConfig(), std::invalid_argument);
  Set("WT_WFC_PROXY_V1", "1");
  EXPECT_TRUE(LoadWfcConfig().proxy_v1);
  Set("WT_WFC_KEEPALIVE_MS", "0");
  EXPECT_THROW(LoadWfcConfig(), std::invalid_argument);
  Set("WT_WFC_KEEPALIVE_MS", "100");
  Set("WT_WFC_GTS_LOGIN_SECONDS", "3601");
  EXPECT_THROW(LoadWfcConfig(), std::invalid_argument);
  Set("WT_WFC_GTS_LOGIN_SECONDS", "1");
  Set("WT_WFC_KEEPALIVE_MS", "501");
  EXPECT_THROW(LoadWfcConfig(), std::invalid_argument);
  Set("WT_WFC_KEEPALIVE_MS", "100");
  EXPECT_EQ(LoadWfcConfig().gts_login_seconds, 1u);
  Set("WT_WFC_NAS_PORT", "0");
  EXPECT_EQ(LoadWfcConfig().nas_port, 0);
  Set("WT_WFC_GP_PORT", "65536");
  EXPECT_THROW(LoadWfcConfig(), std::invalid_argument);
  Set("WT_WFC_GP_PORT", "1234");
  Set("WT_WFC_CONNECTIONS", "513");
  EXPECT_THROW(LoadWfcConfig(), std::invalid_argument);
  Set("WT_WFC_CONNECTIONS", "1");
  Set("WT_WFC_LOGINS_PER_SECOND", "0");
  EXPECT_THROW(LoadWfcConfig(), std::invalid_argument);
  Set("WT_WFC_LOGINS_PER_SECOND", "65");
  EXPECT_THROW(LoadWfcConfig(), std::invalid_argument);
  Set("WT_WFC_LOGINS_PER_SECOND", "1");
  Set("WT_WFC_SERVICE_HOST", "bad/host");
  EXPECT_THROW(LoadWfcConfig(), std::invalid_argument);
}

TEST_F(ConfigTest, WfcDomainAndHttpBindCanBeOverridden) {
  Set("DSWT_DATABASE_URL", "dbname=test");
  Set("WT_WFC_HTTP_ADDRESS", "0.0.0.0");
  Set("WT_WFC_DOMAIN", "wfc.example");
  const auto cfg = LoadWfcConfig();
  EXPECT_EQ(cfg.service_host, "nas.wfc.example");
  EXPECT_EQ(cfg.http_address, "0.0.0.0");
  EXPECT_EQ(cfg.address, "127.0.0.1");
  for (const char *value : {"", "a..test", "-wfc.test", "wfc-.test", "wfc.test.", "wfc.test:80", "wfc/test"}) {
    Set("WT_WFC_DOMAIN", value);
    EXPECT_THROW(LoadWfcConfig(), std::invalid_argument) << value;
  }
}

TEST_F(ConfigTest, LoadsDefaults) {
  const auto config = LoadServerConfig();
  EXPECT_EQ(config.http_address, "0.0.0.0");
  EXPECT_EQ(config.http_port, 8080);
  EXPECT_EQ(config.grpc_address, "127.0.0.1:50051");
  EXPECT_FALSE(config.grpc_target.has_value());
  EXPECT_EQ(config.metrics_port, 0);
}

TEST_F(ConfigTest, SubmissionWorkersDefaultToFourWithinBounds) {
  EXPECT_EQ(LoadServerConfig().submission_workers, 4u);
  Set("WT_SUBMISSION_WORKERS", "8");
  EXPECT_EQ(LoadSubmissionWorkers(), 8u);
  EXPECT_EQ(LoadServerConfig().submission_workers, 8u);
  for (const char *workers : {"", "0", "17", "-1", "+4", "4x"}) {
    Set("WT_SUBMISSION_WORKERS", workers);
    EXPECT_THROW(LoadSubmissionWorkers(), std::invalid_argument) << workers;
  }
}

TEST_F(ConfigTest, BackendUsesTheValidatorWorkerLimit) {
  Set("DSWT_DATABASE_URL", "dbname=synthetic");
  Set("WT_LEGALITY_POLICY", "synthetic-policy");
  EXPECT_EQ(LoadBackendConfig().validator_workers, 2u);
  for (const char *workers : {"", "1", "8"}) {
    Set("WT_VALIDATOR_WORKERS", workers);
    EXPECT_EQ(LoadBackendConfig().validator_workers, *workers ? static_cast<unsigned>(*workers - '0') : 2u);
  }
  for (const char *workers : {"0", "9", "01", "2x", "-1"}) {
    Set("WT_VALIDATOR_WORKERS", workers);
    EXPECT_THROW(LoadBackendConfig(), std::invalid_argument);
  }
}

TEST_F(ConfigTest, MetricsAreOptInWithBoundedPorts) {
  Set("WT_METRICS_PORT", "9091");
  EXPECT_EQ(LoadServerConfig().metrics_port, 9091);
  for (const char *port : {"", "-1", "+1", "65536", "12junk"}) {
    Set("WT_METRICS_PORT", port);
    EXPECT_THROW(LoadMetricsPort(), std::invalid_argument);
  }
}

TEST_F(ConfigTest, LoadsEnvironmentOverrides) {
  Set("WT_HTTP_ADDRESS", "127.0.0.1");
  Set("WT_HTTP_PORT", "9090");
  Set("WT_GRPC_ADDRESS", "127.0.0.1:50052");
  Set("WT_GRPC_TARGET", "backend:50051");
  const auto config = LoadServerConfig();
  EXPECT_EQ(config.http_address, "127.0.0.1");
  EXPECT_EQ(config.http_port, 9090);
  EXPECT_EQ(config.grpc_address, "127.0.0.1:50052");
  EXPECT_EQ(config.grpc_target, "backend:50051");
}

TEST_F(ConfigTest, AllowsEphemeralPort) {
  Set("WT_HTTP_PORT", "0");
  EXPECT_EQ(LoadServerConfig().http_port, 0);
}

TEST_F(ConfigTest, AllowsMaximumPort) {
  Set("WT_HTTP_PORT", "65535");
  EXPECT_EQ(LoadServerConfig().http_port, 65535);
}

TEST_F(ConfigTest, RejectsInvalidPorts) {
  for (const char *port : {"", "invalid", "8080junk", "65536", "-1",
                           "999999999999999999999999999999"}) {
    SCOPED_TRACE(port);
    Set("WT_HTTP_PORT", port);
    EXPECT_THROW(LoadServerConfig(), std::logic_error);
  }
}

TEST_F(ConfigTest, PreservesExplicitlyEmptyBackendTarget) {
  Set("WT_GRPC_TARGET", "");
  const auto config = LoadServerConfig();
  ASSERT_TRUE(config.grpc_target.has_value());
  EXPECT_TRUE(config.grpc_target->empty());
}

TEST_F(ConfigTest, RequiresCompleteTlsConfigurationAndPrivateTradeTargets) {
  Set("WT_TLS_CERTIFICATE", "/synthetic/certificate.pem");
  EXPECT_THROW(LoadServerConfig(), std::invalid_argument);
  Set("WT_TLS_PRIVATE_KEY", "/synthetic/private-key.pem");
  Set("WT_TRADE_TARGET", "127.0.0.1:50053");
  const auto config = LoadServerConfig();
  ASSERT_TRUE(config.tls);
  EXPECT_EQ(config.tls->certificate, "/synthetic/certificate.pem");
  EXPECT_EQ(config.trade_target, "127.0.0.1:50053");
  for (const char *target : {"0.0.0.0:50053", "example.invalid:50053", "127.0.0.1:0", "127.0.0.1:-1", "127.0.0.1:70000", ""}) {
    Set("WT_TRADE_TARGET", target);
    EXPECT_THROW(LoadServerConfig(), std::invalid_argument);
  }
}

TEST_F(ConfigTest, KeepsBackendAndValidatorListenersPrivate) {
  EXPECT_THROW(LoadBackendConfig(), std::invalid_argument);
  Set("DSWT_DATABASE_URL", "dbname=synthetic");
  Set("WT_LEGALITY_POLICY", "synthetic-policy");
  EXPECT_EQ(LoadBackendConfig().address, "127.0.0.1:50053");
  Set("WT_BACKEND_ADDRESS", "0.0.0.0:50053");
  EXPECT_THROW(LoadBackendConfig(), std::invalid_argument);
  Set("WT_BACKEND_ADDRESS", "127.0.0.1:0");
  Set("WT_LEGALITY_TARGET", "public.invalid:50052");
  EXPECT_THROW(LoadBackendConfig(), std::invalid_argument);
  Set("WT_GRPC_ADDRESS", "0.0.0.0:50051");
  EXPECT_THROW(LoadServerConfig(), std::invalid_argument);
}

} // namespace
} // namespace dswt::server
