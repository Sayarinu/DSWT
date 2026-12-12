#include "dns/server.h"

#include <cstdlib>
#include <exception>
#include <iostream>

int main() {
  try {
    dswt::server::dns::Run(dswt::server::dns::LoadConfig());
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return EXIT_FAILURE;
  }
}
