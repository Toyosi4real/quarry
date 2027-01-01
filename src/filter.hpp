// Metadata filters: {"category":"audio","price":{"lt":50},"brand":{"in":["a","b"]}}.
// Every condition must hold; {"$or":[filter, filter]} holds when one of them does. A bare value means equality. A field holding a
// list (tags, say) equals a value when the list contains it. A document without
// the field passes "ne", "nin" and {"exists": false}, and nothing else.
#pragma once
#include <algorithm>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <vector>

#include <nlohmann/json.hpp>

namespace quarry {

using json = nlohmann::json;

// Refuses a field nobody reads. Passing over a misspelt "filter" in silence
// would answer the search as if there were no filter at all.
inline void refuseUnknown(const json& object, const std::string& where, std::initializer_list<const char*> known) {
  for (auto it = object.begin(); it != object.end(); ++it) {
    if (std::find(known.begin(), known.end(), it.key()) != known.end()) continue;
    std::string list;
    for (const char* k : known) list += (list.empty() ? "" : ", ") + std::string(k);
    throw std::invalid_argument("unknown field '" + it.key() + "' in " + where + " (it takes " + list + ")");
  }
}

class Filter {
 public:
  enum class Op { Eq, Ne, Lt, Lte, Gt, Gte, In, Nin, Exists };
  // For 'in' and 'nin' with more than a few strings, those are in `words`, to
  // be looked up rather than compared one by one, and the rest in `value`.
  struct Cond { std::string field; Op op; json value; std::unordered_set<std::string> words = {}; };

  static Filter parse(const json& j) {
    Filter f;
    if (j.is_null()) return f;
    if (!j.is_object()) throw std::invalid_argument("filter must be an object");
    for (auto it = j.begin(); it != j.end(); ++it) {
      const json& v = it.value();
      if (it.key() == "$or") {
        if (!v.is_array() || v.empty()) throw std::invalid_argument("'$or' needs a list of filters, of which at least one must hold");
        std::vector<Filter> options;
        for (const json& option : v) {
          options.push_back(parse(option));
          if (options.back().empty()) throw std::invalid_argument("'$or' holds an empty filter, which every document passes");
        }
        f.either_.push_back(std::move(options));
        continue;
      }
      if (!v.is_object()) {
        if (v.is_array() || v.is_null()) throw std::invalid_argument("filter on '" + it.key() + "' must be a value or an object of operators");
        f.conds_.push_back({it.key(), Op::Eq, v});
        continue;
      }
      if (v.empty()) throw std::invalid_argument("filter on '" + it.key() + "' has no operator");
      for (auto op = v.begin(); op != v.end(); ++op) {
        Op o;
        const std::string& name = op.key();
        if (name == "eq") o = Op::Eq; else if (name == "ne") o = Op::Ne;
        else if (name == "lt") o = Op::Lt; else if (name == "lte") o = Op::Lte;
        else if (name == "gt") o = Op::Gt; else if (name == "gte") o = Op::Gte;
        else if (name == "in") o = Op::In; else if (name == "nin") o = Op::Nin;
        else if (name == "exists") o = Op::Exists;
        else throw std::invalid_argument("unknown filter operator '" + name + "' on '" + it.key() + "' (use eq, ne, lt, lte, gt, gte, in, nin or exists)");
        if ((o == Op::In || o == Op::Nin) && !op.value().is_array()) throw std::invalid_argument("'" + name + "' on '" + it.key() + "' needs a list");
        if (o == Op::Exists && !op.value().is_boolean()) throw std::invalid_argument("'exists' on '" + it.key() + "' must be true or false");
        if ((o == Op::Lt || o == Op::Lte || o == Op::Gt || o == Op::Gte) && !op.value().is_number() && !op.value().is_string())
          throw std::invalid_argument("'" + name + "' on '" + it.key() + "' needs a number or a string");
        f.conds_.push_back({it.key(), o, op.value()});
        if ((o == Op::In || o == Op::Nin) && op.value().size() > 8) {
          Cond& c = f.conds_.back();
          c.value = json::array();
          for (const json& x : op.value()) {
            if (x.is_string()) c.words.insert(x.get<std::string>()); else c.value.push_back(x);
          }
        }
      }
    }
    return f;
  }

  bool empty() const { return conds_.empty() && either_.empty(); }

  bool matches(const json& meta) const {
    for (const Cond& c : conds_) {
      auto it = meta.is_object() ? meta.find(c.field) : meta.end();
      if (!meta.is_object() || it == meta.end()) {
        if (c.op == Op::Ne || c.op == Op::Nin || (c.op == Op::Exists && !c.value.get<bool>())) continue;
        return false;
      }
      const json& v = *it;
      bool ok = false;
      switch (c.op) {
        case Op::Eq: ok = equals(v, c.value); break;
        case Op::Ne: ok = !equals(v, c.value); break;
        case Op::In:
        case Op::Nin:
          ok = holdsOne(v, c.words);
          for (const json& x : c.value) { if (ok) break; ok = equals(v, x); }
          if (c.op == Op::Nin) ok = !ok;
          break;
        case Op::Exists: ok = c.value.get<bool>(); break;
        default: {
          int cmp = 0;
          if (v.is_number() && c.value.is_number()) {
            cmp = compareNumbers(v, c.value);
          } else if (v.is_string() && c.value.is_string()) {
            cmp = v.get_ref<const std::string&>().compare(c.value.get_ref<const std::string&>());
            cmp = cmp < 0 ? -1 : (cmp > 0 ? 1 : 0);
          } else {
            return false;
          }
          ok = (c.op == Op::Lt && cmp < 0) || (c.op == Op::Lte && cmp <= 0) ||
               (c.op == Op::Gt && cmp > 0) || (c.op == Op::Gte && cmp >= 0);
        }
      }
      if (!ok) return false;
    }
    for (const auto& options : either_)
      if (std::none_of(options.begin(), options.end(), [&](const Filter& f) { return f.matches(meta); })) return false;
    return true;
  }

 private:
  // -1, 0 or 1. Whole numbers are compared as such: through a double, ids and
  // timestamps above 2^53 that differ by one would count as the same number.
  static int compareNumbers(const json& a, const json& b) {
    auto order = [](auto x, auto y) { return x < y ? -1 : (x > y ? 1 : 0); };
    if (!a.is_number_integer() || !b.is_number_integer()) return order(a.get<double>(), b.get<double>());
    // Only a value stored as unsigned can be above the signed range.
    auto negative = [](const json& v) { return !v.is_number_unsigned() && v.get<int64_t>() < 0; };
    if (negative(a) != negative(b)) return negative(a) ? -1 : 1;
    return negative(a) ? order(a.get<int64_t>(), b.get<int64_t>()) : order(a.get<uint64_t>(), b.get<uint64_t>());
  }

  static bool same(const json& a, const json& b) {
    return a.is_number() && b.is_number() ? compareNumbers(a, b) == 0 : a == b;
  }

  // Whether the field is one of `words`, or a list that contains one.
  static bool holdsOne(const json& field, const std::unordered_set<std::string>& words) {
    if (words.empty()) return false;
    if (field.is_string()) return words.count(field.get_ref<const std::string&>()) > 0;
    if (field.is_array()) for (const json& x : field) if (x.is_string() && words.count(x.get_ref<const std::string&>())) return true;
    return false;
  }

  static bool equals(const json& field, const json& want) {
    if (same(field, want)) return true;
    if (!field.is_array() || want.is_array()) return false;
    for (const json& x : field) if (same(x, want)) return true;
    return false;
  }

  std::vector<Cond> conds_;
  std::vector<std::vector<Filter>> either_;   // of each list, at least one must match
};

}  // namespace quarry
