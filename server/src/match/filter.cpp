#include "filter.h"

#include <charconv>
#include <cctype>

namespace dswt::match {
namespace {
constexpr unsigned kMaxDepth = 8;
constexpr unsigned kMaxTerms = 64;

bool WordChar(char c) {
  return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
}

std::optional<std::int64_t> Integer(std::string_view s) {
  std::int64_t n = 0;
  auto [end, error] = std::from_chars(s.data(), s.data() + s.size(), n);
  if (error != std::errc{} || end != s.data() + s.size()) return std::nullopt;
  return n;
}
} // namespace

class Filter::Parser {
public:
  Parser(Filter &filter, std::string_view input) : filter_(filter), input_(input) {
    if (input.size() > kMaxFilterBytes) throw InvalidPacket{};
    Trim();
    if (!input_.empty()) Expression(0);
    Trim();
    if (!input_.empty()) throw InvalidPacket{};
  }
private:
  Filter &filter_;
  std::string_view input_;
  void Trim() {
    while (!input_.empty() && std::isspace(static_cast<unsigned char>(input_.front()))) input_.remove_prefix(1);
  }
  bool Consume(std::string_view literal) {
    Trim();
    if (!input_.starts_with(literal)) return false;
    input_.remove_prefix(literal.size());
    return true;
  }
  bool Keyword(std::string_view keyword) {
    Trim();
    if (input_.size() < keyword.size() ||
        (input_.size() > keyword.size() && WordChar(input_[keyword.size()]))) return false;
    for (std::size_t i = 0; i < keyword.size(); ++i)
      if (std::tolower(static_cast<unsigned char>(input_[i])) != keyword[i]) return false;
    input_.remove_prefix(keyword.size());
    return true;
  }
  std::string Word() {
    Trim();
    std::size_t n = 0;
    while (n < input_.size() && WordChar(input_[n])) ++n;
    if (!n || n > kMaxIdentifierBytes) throw InvalidPacket{};
    std::string value(input_.substr(0, n));
    input_.remove_prefix(n);
    return value;
  }
  void Emit(Term term) {
    if (filter_.program_.size() == kMaxTerms) throw InvalidPacket{};
    filter_.program_.push_back(std::move(term));
  }
  void Expression(unsigned depth) {
    Conjunction(depth);
    while (Keyword("or")) {
      Conjunction(depth);
      Emit({Op::Or, {}, {}, Kind::Integer});
    }
  }
  void Conjunction(unsigned depth) {
    Atom(depth);
    while (Keyword("and")) {
      Atom(depth);
      Emit({Op::And, {}, {}, Kind::Integer});
    }
  }
  void Atom(unsigned depth) {
    if (Consume("(")) {
      if (depth == kMaxDepth) throw InvalidPacket{};
      Expression(depth + 1);
      if (!Consume(")")) throw InvalidPacket{};
      return;
    }
    Term term{Op::Equal, Word(), {}, Kind::Integer};
    if (Consume("!=")) term.op = Op::Unequal;
    else if (Consume("<")) term.op = Op::Less;
    else if (!Consume("=")) throw InvalidPacket{};
    if (Consume("'")) {
      auto end = input_.find('\'');
      if (end > kMaxFieldValue || term.op == Op::Less) throw InvalidPacket{};
      term.right = input_.substr(0, end);
      input_.remove_prefix(end + 1);
      term.kind = Kind::String;
    } else {
      bool negative = Consume("-");
      term.right = Word();
      if (negative) term.right.insert(0, "-");
      if (!Integer(term.right)) {
        if (negative || std::isdigit(static_cast<unsigned char>(term.right.front()))) throw InvalidPacket{};
        term.kind = Kind::Field;
      }
    }
    Emit(std::move(term));
  }
};

Filter::Filter(std::string_view expression) { Parser parser(*this, expression); }

bool Filter::Matches(const Fields &fields) const {
  std::array<bool, kMaxTerms> stack{};
  std::size_t n = 0;
  for (const auto &term : program_) {
    if (term.op == Op::And || term.op == Op::Or) {
      const bool right = stack[--n];
      stack[n - 1] = term.op == Op::And ? stack[n - 1] && right : stack[n - 1] || right;
      continue;
    }
    auto &result = stack[n++];
    result = false;
    auto left = fields.find(term.left);
    if (left == fields.end()) continue;
    if (term.kind == Kind::String) {
      result = term.op == Op::Equal ? left->second == term.right : left->second != term.right;
      continue;
    }
    std::string_view rhs = term.right;
    if (term.kind == Kind::Field) {
      auto right = fields.find(rhs);
      if (right == fields.end()) continue;
      rhs = right->second;
    }
    const auto a = Integer(left->second), b = Integer(rhs);
    if (a && b) {
      if (term.op == Op::Less) result = *a < *b;
      else result = term.op == Op::Equal ? *a == *b : *a != *b;
    }
  }
  return n == 0 || stack[0];
}
} // namespace dswt::match
