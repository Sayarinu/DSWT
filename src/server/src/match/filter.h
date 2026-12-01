#pragma once
#include "wire.h"

#include <vector>

namespace dswt::match {
inline constexpr std::size_t kMaxFilterBytes = 511;
class Filter {
public:
  explicit Filter(std::string_view expression);
  bool Matches(const Fields &fields) const;
private:
  enum class Op { Equal, Unequal, Less, And, Or };
  enum class Kind { Integer, Field, String };
  struct Term { Op op; std::string left, right; Kind kind; };
  std::vector<Term> program_;
  class Parser;
};
} // namespace dswt::match
