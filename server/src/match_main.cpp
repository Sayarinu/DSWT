#include "match/service.h"

#include <cstdlib>
#include <exception>
#include <iostream>

int main() {
  try {
    dswt::match::Run(dswt::match::LoadConfig());
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return EXIT_FAILURE;
  }
}
