// SPDX-License-Identifier: GPL-3.0-or-later
#include "drc/rule_engine.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <cstdlib>
#include <string_view>

namespace tmk::drc {

// hasExactNetclass() in a rule KiCad compiles itself (model::CustomRule::implicit); no condition text can spell this name.
constexpr std::string_view kImplicitExactNetclass = "hasExactNetclass#implicit";

// ---------------------------------------------------------------------------------------------------------
// Condition expressions: a small recursive-descent parser for the subset of KiCad's rule language used in
// practice: A./B. properties, string/number literals, comparisons, && || ! and a few functions.
// ---------------------------------------------------------------------------------------------------------
struct EvalCtx {
  const RuleEngine* eng;
  const CopperItem* a;
  const CopperItem* b;
  int layer;
  bool unknown = false;  // set when an unsupported property or function is evaluated
};

struct Value {
  enum class K { Undef, Bool, Str, Num, NoLayer } k = K::Undef;
  bool b = false;
  std::string s;
  double n = 0;
  bool truthy() const { return k == K::Bool ? b : k == K::Num ? n != 0 : k == K::Str ? !s.empty() : false; }
};

class Condition {
 public:
  struct Node {
    enum class Op { Or, And, Not, Eq, Ne, Lt, Le, Gt, Ge, Lit, Prop, Call } op;
    std::vector<std::unique_ptr<Node>> kids;
    Value lit;
    char who = 'A';       // A or B
    std::string name;     // property or function name
    std::vector<std::string> args;
    // Area and courtyard functions: zones or courtyard entries whose name matches args[0], resolved once
    // (bind): the router asks these functions for every lattice point it visits.
    std::vector<int> bound;
  };

  static std::unique_ptr<Condition> parse(const std::string& text, std::string& err) {
    auto c = std::make_unique<Condition>();
    c->src_ = text;
    c->pos_ = 0;
    try {
      c->root_ = c->parse_and();
      c->skip();
      if (c->pos_ != c->src_.size()) throw std::runtime_error("unexpected '" + c->src_.substr(c->pos_, 10) + "'");
      // libeval_compiler rejects a lone numeric literal without units, even in an unused OR branch.
      if (c->numeric_count_ == 1 && c->missing_units_) throw std::runtime_error("numeric literal is missing units");
    } catch (const std::exception& e) {
      err = e.what();
      return nullptr;
    }
    return c;
  }

  bool eval(EvalCtx& ctx) const { return eval(*root_, ctx).truthy(); }
  // True when every property and function the condition reads is in `names` (literals only: true).
  bool references_only(std::initializer_list<std::string_view> names) const { return references_only(*root_, names); }
  // Property or function names used by either item.
  bool references(std::initializer_list<std::string_view> names) const { return references(*root_, names); }
  // First property or function that prop() / call() below do not evaluate and that is not one of KiCad's
  // functions either ("" if none): KiCad does not compile such a condition, and the rule is dropped.
  std::string unsupported() const { return unsupported(*root_); }
  // First function that KiCad knows and call() below does not evaluate ("" if none).
  std::string unevaluated() const { return unevaluated(*root_); }
  // KiCad's own rules (model::CustomRule::implicit): their hasExactNetclass() is evaluated (see call()).
  void mark_implicit() { mark_implicit(*root_); }
  // Resolves the name patterns of area and courtyard functions against the board.
  void bind(const model::Board& b, const CourtyardCache& courtyards) { bind(*root_, b, courtyards); }

 private:
  void skip() {
    while (pos_ < src_.size() && std::isspace(static_cast<unsigned char>(src_[pos_]))) ++pos_;
  }
  bool eat(std::string_view tok) {
    skip();
    if (src_.compare(pos_, tok.size(), tok) == 0) {
      pos_ += tok.size();
      return true;
    }
    return false;
  }
  std::unique_ptr<Node> make(Node::Op op) {
    auto n = std::make_unique<Node>();
    n->op = op;
    return n;
  }
  // KiCad's grammar gives || a higher precedence than && and puts ! above the comparisons, unlike C:
  // `a && b || c` is `a && (b || c)`, and `!A.NetName == 'X'` compares the negation with 'X' (never equal).
  // Measured with KiCad 10.0.6: corpus cases precedence_* (doc 05 §33).
  std::unique_ptr<Node> parse_and() {
    auto l = parse_or();
    while (eat("&&")) {
      auto n = make(Node::Op::And);
      n->kids.push_back(std::move(l));
      n->kids.push_back(parse_or());
      l = std::move(n);
    }
    return l;
  }
  std::unique_ptr<Node> parse_or() {
    auto l = parse_compare();
    while (eat("||")) {
      auto n = make(Node::Op::Or);
      n->kids.push_back(std::move(l));
      n->kids.push_back(parse_compare());
      l = std::move(n);
    }
    return l;
  }
  std::unique_ptr<Node> parse_compare() {
    auto l = parse_not();
    for (const auto& [token, op] : {std::pair{"==", Node::Op::Eq}, {"!=", Node::Op::Ne},
                                   {"<=", Node::Op::Le}, {">=", Node::Op::Ge},
                                   {"<", Node::Op::Lt}, {">", Node::Op::Gt}}) {
      if (!eat(token)) continue;
      auto n = make(op);
      n->kids.push_back(std::move(l));
      n->kids.push_back(parse_not());
      return n;
    }
    return l;
  }
  std::unique_ptr<Node> parse_not() {
    skip();
    if (pos_ < src_.size() && src_[pos_] == '!' && (pos_ + 1 >= src_.size() || src_[pos_ + 1] != '=')) {
      ++pos_;
      auto n = make(Node::Op::Not);
      n->kids.push_back(parse_not());
      return n;
    }
    return parse_term();
  }
  std::string read_string() {
    const char q = src_[pos_++];
    std::string s;
    while (pos_ < src_.size() && src_[pos_] != q) s += src_[pos_++];
    // KiCad lets a terminal single-quoted string run to the end of the condition.
    if (pos_ == src_.size() && q != '\'') throw std::runtime_error("unterminated string");
    if (pos_ < src_.size()) ++pos_;
    return s;
  }
  std::unique_ptr<Node> parse_term() {
    skip();
    if (pos_ >= src_.size()) throw std::runtime_error("unexpected end");
    const char c = src_[pos_];
    if (c == '(') {
      ++pos_;
      auto n = parse_and();
      if (!eat(")")) throw std::runtime_error("missing ')'");
      return n;
    }
    if (c == '\'' || c == '"') {
      auto n = make(Node::Op::Lit);
      n->lit.k = Value::K::Str;
      n->lit.s = read_string();
      return n;
    }
    if (std::isdigit(static_cast<unsigned char>(c)) || c == '-' || c == '+' || c == '.') {
      // KiCad's numbers are an optional sign, digits and an optional fraction: ".3mm" and "3e-1mm" do not
      // compile there (number_leading_dot, number_exponent), and strtod would also take hexadecimal.
      std::size_t e = pos_ + ((c == '-' || c == '+') ? 1 : 0);
      const std::size_t digits = e;
      while (e < src_.size() && std::isdigit(static_cast<unsigned char>(src_[e]))) ++e;
      if (e == digits) throw std::runtime_error("invalid number");
      if (e < src_.size() && src_[e] == '.') {
        ++e;
        while (e < src_.size() && std::isdigit(static_cast<unsigned char>(src_[e]))) ++e;
      }
      const double number = std::strtod(src_.substr(pos_, e - pos_).c_str(), nullptr);
      if (!std::isfinite(number)) throw std::runtime_error("invalid number");
      pos_ = e;
      skip();
      const std::size_t unit_start = pos_;
      while (pos_ < src_.size() && std::isalpha(static_cast<unsigned char>(src_[pos_]))) ++pos_;
      const std::string unit = src_.substr(unit_start, pos_ - unit_start);
      double scale = 1;
      if (unit == "mm") scale = 1e6;
      else if (unit == "mil") scale = 25400;
      else if (unit == "in") scale = 25400000;
      else if (unit == "ps") scale = 1e6;  // KiCad's internal time unit is the attosecond.
      else if (unit == "fs") scale = 1000;
      else if (unit == "deg") scale = 1;
      else if (!unit.empty()) throw std::runtime_error("unknown unit '" + unit + "'");
      ++numeric_count_;
      missing_units_ = missing_units_ || unit.empty();
      auto n = make(Node::Op::Lit);
      n->lit.k = Value::K::Num;
      n->lit.n = number * scale;
      return n;
    }
    // Identifier: A.Prop, B.func(args), or a bare word (true/false).
    std::size_t b = pos_;
    while (pos_ < src_.size() && (std::isalnum(static_cast<unsigned char>(src_[pos_])) || src_[pos_] == '_' || src_[pos_] == '.')) ++pos_;
    std::string id = src_.substr(b, pos_ - b);
    if (id.empty()) throw std::runtime_error(std::string("unexpected '") + c + "'");
    if (id == "true" || id == "false") {
      auto n = make(Node::Op::Lit);
      n->lit.k = Value::K::Bool;
      n->lit.b = id == "true";
      return n;
    }
    auto n = make(Node::Op::Prop);
    if (id.size() > 2 && (id[0] == 'A' || id[0] == 'B') && id[1] == '.') {
      n->who = id[0];
      n->name = id.substr(2);
    } else {
      n->name = id;
    }
    if (eat("(")) {
      n->op = Node::Op::Call;
      skip();
      while (!eat(")")) {
        skip();
        if (pos_ < src_.size() && (src_[pos_] == '\'' || src_[pos_] == '"')) n->args.push_back(read_string());
        else throw std::runtime_error("function arguments must be strings");
        eat(",");
      }
    }
    return n;
  }

  static bool references(const Node& n, std::initializer_list<std::string_view> names) {
    if ((n.op == Node::Op::Prop || n.op == Node::Op::Call) && std::find(names.begin(), names.end(), n.name) != names.end()) return true;
    for (const auto& k : n.kids)
      if (references(*k, names)) return true;
    return false;
  }

  static bool references_only(const Node& n, std::initializer_list<std::string_view> names) {
    if ((n.op == Node::Op::Prop || n.op == Node::Op::Call) && std::find(names.begin(), names.end(), n.name) == names.end()) return false;
    for (const auto& k : n.kids)
      if (!references_only(*k, names)) return false;
    return true;
  }

  static std::string unsupported(const Node& n) {
    static constexpr std::string_view props[] = {"NetClass", "NetName", "Net", "Type", "Layer", "L", "Reference", "Pad_Type", "Pad_Number",
                                                 "Pin_Name", "Width", "Size_X", "Size_Y", "Position_X", "Position_Y"};
    static constexpr std::string_view calls[] = {"isPlated", "existsOnLayer", "insideArea", "intersectsArea", "enclosedByArea", "inDiffPair",
                                                 kImplicitExactNetclass, "hasNetclass", "memberOfFootprint", "intersectsCourtyard", "intersectsFrontCourtyard", "intersectsBackCourtyard"};
    if (n.op == Node::Op::Prop && std::find(std::begin(props), std::end(props), n.name) == std::end(props)) return n.name;
    if (n.op == Node::Op::Call && std::find(std::begin(calls), std::end(calls), n.name) == std::end(calls) && !kicad_only(n.name))
      return n.name + "()";
    for (const auto& k : n.kids)
      if (auto u = unsupported(*k); !u.empty()) return u;
    return {};
  }

  // Functions of KiCad 10 that TraceMaker does not evaluate (each measured with KiCad 10.0.6: a rule
  // "A.NetName == 'X' || A.<function>(...)" still selects the X items, corpus cases kicad_function_*). KiCad
  // applies these rules, so they are not dropped like a rule with an unknown symbol: the call is undefined
  // (false) here, as before D80, and a disallow whose evaluation reached it does not fire (disallow_hit).
  static bool kicad_only(std::string_view name) {
    static constexpr std::string_view names[] = {
        "hasExactNetclass", "hasComponentClass", "fromTo", "isMicroVia", "isBlindBuriedVia", "isBlindVia",
        "isBuriedVia", "isCoupledDiffPair", "getField", "memberOf", "memberOfGroup", "memberOfSheet",
        "memberOfSheetOrChildren", "insideCourtyard", "insideFrontCourtyard", "insideBackCourtyard"};
    return std::find(std::begin(names), std::end(names), name) != std::end(names);
  }
  static std::string unevaluated(const Node& n) {
    if (n.op == Node::Op::Call && kicad_only(n.name)) return n.name + "()";
    for (const auto& k : n.kids)
      if (auto u = unevaluated(*k); !u.empty()) return u;
    return {};
  }

  static void mark_implicit(Node& n) {
    if (n.op == Node::Op::Call && n.name == "hasExactNetclass") n.name = kImplicitExactNetclass;
    for (auto& k : n.kids) mark_implicit(*k);
  }

  static bool area_call(const Node& n) {
    return n.op == Node::Op::Call && !n.args.empty() && (n.name == "insideArea" || n.name == "intersectsArea" || n.name == "enclosedByArea");
  }
  static bool courtyard_call(const Node& n) {
    return n.op == Node::Op::Call && !n.args.empty() &&
           (n.name == "intersectsCourtyard" || n.name == "intersectsFrontCourtyard" || n.name == "intersectsBackCourtyard");
  }
  static void bind(Node& n, const model::Board& b, const CourtyardCache& courtyards) {
    if (area_call(n)) {
      for (std::size_t z = 0; z < b.zones.size(); ++z)
        if (model::wildcard_match(n.args[0], b.zones[z].name)) n.bound.push_back(static_cast<int>(z));
    } else if (courtyard_call(n)) {
      n.bound = courtyard_entries(courtyards, n.args[0]);
    }
    for (auto& k : n.kids) bind(*k, b, courtyards);
  }

  static bool str_eq(const Value& l, const Value& r) {
    // Exact, as in KiCad: a literal is its decimal value times the unit scale in double precision, so
    // "A.Width == 1.001mm" (1000999.9999999999 nm) does not match a 1001000 nm track (number_inexact_*).
    if (l.k == Value::K::Num && r.k == Value::K::Num) return l.n == r.n;
    // KiCad's layer value rejects its unset ID even against '*'; it is not a missing property.
    if (l.k == Value::K::NoLayer || r.k == Value::K::NoLayer) return false;
    if (l.k != r.k) return false;
    if (l.k == Value::K::Bool || r.k == Value::K::Bool) return l.truthy() == r.truthy();
    // KiCad compares strings case-insensitively with wildcard support on either side.
    auto low = [](std::string s) {
      for (auto& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
      return s;
    };
    const std::string a = low(l.s), b = low(r.s);
    return model::wildcard_match(b, a) || model::wildcard_match(a, b);
  }

  Value prop(const Node& n, EvalCtx& ctx) const {
    const CopperItem* it = n.who == 'A' ? ctx.a : ctx.b;
    Value v;
    if (!it) return v;  // B absent (single-item constraint): undefined → false
    const auto& b = ctx.eng->b_;
    v.k = Value::K::Str;
    if (n.name == "NetClass") v.s = ctx.eng->netclass(*it).name;
    else if (n.name == "NetName") v.s = b.nets[static_cast<std::size_t>(it->net)].name;
    else if (n.name == "Net") {
      // KiCad's Net is the net code, a number (PROPERTY_ENUM<BOARD_CONNECTED_ITEM, int>): `A.Net != B.Net` compares the nets of the two
      // items, 0 being no net (issue #52). A literal code depends on the numbering of the file being read.
      v.k = Value::K::Num;
      v.n = static_cast<double>(it->net);
    }
    else if (n.name == "Type") v.s = it->kind == ItemKind::Arc ? "Track" : kind_name(it->kind);
    else if (n.name == "L") return {};
    else if (n.name == "Layer") {
      // Vias have no own layer; pads use the footprint side even when their copper is multilayer.
      if (it->kind == ItemKind::Via) return {};
      if (it->kind == ItemKind::Pad && it->footprint >= 0) {
        v.s = b.footprints[static_cast<std::size_t>(it->footprint)].back ? "B.Cu" : "F.Cu";
      } else {
        // Multilayer zones expose an unset layer ID, not the copper projection's fill layer.
        const model::LayerMask layers = it->kind == ItemKind::Zone
                                           ? b.zones[static_cast<std::size_t>(it->index)].copper
                                           : it->layers;
        if (!layers || (layers & (layers - 1))) {
          v.k = it->kind == ItemKind::Zone ? Value::K::NoLayer : Value::K::Undef;
          return v;
        }
        int layer = 0;
        while (!(layers & model::layer_bit(layer))) ++layer;
        v.s = b.copper_name(layer);
      }
    } else if (n.name == "Reference")
      v.s = it->footprint >= 0 ? b.footprints[static_cast<std::size_t>(it->footprint)].reference : "";
    else if (n.name == "Pad_Type" && it->kind == ItemKind::Pad) {
      static const char* names[] = {"SMD", "Through-hole", "NPTH, mechanical", "Edge connector"};
      v.s = names[static_cast<int>(b.pads[static_cast<std::size_t>(it->index)].type)];
    } else if (n.name == "Pad_Number" || n.name == "Pin_Name") {
      // Pad properties: undefined on other items. Both compare as strings, case-insensitive with wildcards, like NetName. KiCad
      // gives NPTH and aperture pads no number (PAD::CanHaveNumber), so theirs is empty (rule_parity pad_number_ne, issue #65).
      if (it->kind != ItemKind::Pad || it->index < 0) return {};
      const auto& pad = b.pads[static_cast<std::size_t>(it->index)];
      if (n.name == "Pin_Name") v.s = pad.pinfunction;
      else if (pad.type != model::PadType::NpThruHole && pad.copper) v.s = pad.number;
    } else if (n.name == "Width") {
      // Only tracks and arcs have a Width in KiCad. A via's diameter (CopperItem::width) is not one: for pads and
      // vias the property is undefined (== and != false, relational comparisons see 0).
      if (it->kind != ItemKind::Track && it->kind != ItemKind::Arc) return {};
      v.k = Value::K::Num;
      v.n = static_cast<double>(it->width);
    } else if (n.name == "Size_X" || n.name == "Size_Y") {
      if (it->kind != ItemKind::Pad || it->index < 0) return {};
      const auto& pad = b.pads[static_cast<std::size_t>(it->index)];
      v.k = Value::K::Num;
      v.n = static_cast<double>(n.name == "Size_X" ? pad.size_x : pad.size_y);
    } else if (n.name == "Position_X" || n.name == "Position_Y") {
      if (it->kind != ItemKind::Via && it->kind != ItemKind::Pad) return {};
      v.k = Value::K::Num;
      v.n = static_cast<double>(n.name == "Position_X" ? it->pos.x : it->pos.y);
    } else {
      ctx.unknown = true;
      v.k = Value::K::Undef;
    }
    return v;
  }

  // Area and courtyard functions of a zone fill are remembered by (condition node, zone, fill): a fill has tens
  // of thousands of points and is asked again for every pair it is in. Other items are computed each time, and so
  // is a zone asked as a whole (sub < 0, the refill's outline on one layer): its answer depends on the layer, which
  // the key does not hold, and the refill asks for all layers at once.
  template <class F> static bool cached_for_fill(const Node& n, const CopperItem& it, EvalCtx& ctx, F&& compute) {
    if (it.kind != ItemKind::Zone || it.sub < 0) return compute();
    const std::tuple<const void*, int, int> key{&n, it.index, it.sub};
    {
      const std::lock_guard lock(ctx.eng->area_mutex_);
      if (const auto f = ctx.eng->area_cache_.find(key); f != ctx.eng->area_cache_.end()) return f->second;
    }
    const bool result = compute();
    const std::lock_guard lock(ctx.eng->area_mutex_);
    ctx.eng->area_cache_[key] = result;
    return result;
  }

  Value call(const Node& n, EvalCtx& ctx) const {
    const CopperItem* it = n.who == 'A' ? ctx.a : ctx.b;
    Value v;
    v.k = Value::K::Bool;
    if (!it) return v;
    const auto& b = ctx.eng->b_;
    if (n.name == "isPlated") {
      v.b = it->kind == ItemKind::Via || (it->kind == ItemKind::Pad && b.pads[static_cast<std::size_t>(it->index)].type == model::PadType::ThruHole);
    } else if (n.name == "existsOnLayer" && !n.args.empty()) {
      const int l = b.copper_index(n.args[0]);
      v.b = l >= 0 && ((it->span ? it->span : it->layers) & model::layer_bit(l));  // IsOnLayer: the padstack's layers, with copper or not
    } else if (area_call(n)) {
      const bool enclosure = n.name == "enclosedByArea";
      v.b = cached_for_fill(n, *it, ctx, [&] {
        for (const int zi : n.bound) {
          // Boxes first: an item outside an area's box can neither meet it nor be enclosed by it.
          const geom::Box& zb = ctx.eng->zone_box_[static_cast<std::size_t>(zi)];
          const geom::Box& ib = it->box;
          if (!ib.empty() && (enclosure ? (ib.x0 < zb.x0 || ib.y0 < zb.y0 || ib.x1 > zb.x1 || ib.y1 > zb.y1) : !ib.intersects(zb))) continue;
          if (area_matches(*it, b.zones[static_cast<std::size_t>(zi)], enclosure)) return true;
        }
        return false;
      });
    } else if (courtyard_call(n)) {
      v.b = cached_for_fill(n, *it, ctx, [&] { return courtyard_matches(*it, ctx.eng->courtyards_, n.bound, n.name); });
    } else if (n.name == "inDiffPair" && !n.args.empty()) {
      // KiCad: true when the item's net is one half of a differential pair whose base name (without the final
      // P/N or +/-) matches the pattern.
      // KiCad matches the base name, or with a trailing underscore the base without it (pcbexpr_functions.cpp, inDiffPairFunc).
      const auto net = static_cast<std::size_t>(it->net);
      if (it->net != 0 && net < ctx.eng->dp_partner_.size() && ctx.eng->dp_partner_[net] != 0) {
        const std::string& base = ctx.eng->dp_base_[net];
        v.b = model::wildcard_match(n.args[0], base) ||
              (!base.empty() && base.back() == '_' && model::wildcard_match(n.args[0], std::string_view(base).substr(0, base.rfind('_'))));
      }
    } else if (n.name == "hasNetclass" && !n.args.empty()) {
      // KiCad: the item's effective net class contains a class of that name (NETCLASS::ContainsNetclassWithName),
      // compared exactly. QA board time_calculations (doc 05 §59) and rule_parity has_netclass_* check it.
      const auto net = static_cast<std::size_t>(it->net);
      if (net < ctx.eng->net_classes_.size()) {
        const auto& cs = ctx.eng->net_classes_[net];
        v.b = std::find(cs.begin(), cs.end(), n.args[0]) != cs.end();
      }
    } else if (n.name == kImplicitExactNetclass && !n.args.empty()) {
      // hasExactNetclass() in the rules KiCad compiles itself (tuning profiles, doc 05 §58): the name of the item's effective net class,
      // compared exactly (pcbexpr_functions.cpp). In a user's rule KiCad 10.0.6 never matches it (rule_parity static_exact_class_*), so
      // there it stays one of the unevaluated functions.
      v.b = !n.args[0].empty() && ctx.eng->netclass(*it).name == n.args[0];
    } else if (n.name == "memberOfFootprint" && !n.args.empty()) {
      if (it->footprint >= 0) {
        const auto& fp = b.footprints[static_cast<std::size_t>(it->footprint)];
        v.b = footprint_selected(n.args[0], fp.reference, fp.lib_id);
      }
    } else {
      ctx.unknown = true;
      v.k = Value::K::Undef;
    }
    return v;
  }

  Value eval(const Node& n, EvalCtx& ctx) const {
    Value v;
    v.k = Value::K::Bool;
    switch (n.op) {
      case Node::Op::Or: v.b = eval(*n.kids[0], ctx).truthy() || eval(*n.kids[1], ctx).truthy(); return v;
      case Node::Op::And: v.b = eval(*n.kids[0], ctx).truthy() && eval(*n.kids[1], ctx).truthy(); return v;
      case Node::Op::Not: v.b = !eval(*n.kids[0], ctx).truthy(); return v;
      case Node::Op::Eq:
      case Node::Op::Ne:
      case Node::Op::Lt:
      case Node::Op::Le:
      case Node::Op::Gt:
      case Node::Op::Ge: {
        const Value l = eval(*n.kids[0], ctx), r = eval(*n.kids[1], ctx);
        if ((n.op == Node::Op::Eq || n.op == Node::Op::Ne) && (l.k == Value::K::Undef || r.k == Value::K::Undef)) return v;
        switch (n.op) {
          case Node::Op::Eq: v.b = str_eq(l, r); break;
          case Node::Op::Ne: v.b = !str_eq(l, r); break;
          case Node::Op::Lt: v.b = l.n < r.n; break;
          case Node::Op::Le: v.b = l.n <= r.n; break;
          case Node::Op::Gt: v.b = l.n > r.n; break;
          case Node::Op::Ge: v.b = l.n >= r.n; break;
          default: break;
        }
        return v;
      }
      case Node::Op::Lit: return n.lit;
      case Node::Op::Prop: return prop(n, ctx);
      case Node::Op::Call: return call(n, ctx);
    }
    return v;
  }

  std::string src_;
  std::size_t pos_ = 0;
  std::size_t numeric_count_ = 0;
  bool missing_units_ = false;
  std::unique_ptr<Node> root_;
};

// ---------------------------------------------------------------------------------------------------------

DpSuffix match_dp_suffix(std::string_view name) {
  // KiCad's loop also counts the polarity character, so `count` is the length of the suffix from it to the end.
  DpSuffix r;
  std::size_t count = 0;
  char other = 0;
  for (auto it = name.rbegin(); it != name.rend(); ++it) {
    const char ch = *it;
    ++count;
    if ((ch >= '0' && ch <= '9') || ch == '_') continue;
    if (ch == '+' || ch == 'P') r.polarity = 1;
    else if (ch == '-' || ch == 'N') r.polarity = -1;
    else return {};
    other = ch == '+' ? '-' : ch == '-' ? '+' : ch == 'P' ? 'N' : 'P';
    break;
  }
  if (r.polarity == 0) return {};
  r.base = std::string(name.substr(0, name.size() - count));
  r.complement = r.base + other + std::string(name.substr(name.size() - count + 1));
  return r;
}

RuleEngine::RuleEngine(const model::Board& b, const model::DesignRules& r) : b_(b), r_(r), router_hole_(std::max<Coord>(r.minimums.hole_clearance, 0)),
      router_h2h_(std::max<Coord>(r.minimums.hole_to_hole, 0)), router_edge_(std::max<Coord>(r.minimums.copper_edge_clearance, 0)) {
  for (const auto& rule : r_.custom) {
    Compiled c{&rule, nullptr, true};
    if (!rule.condition.empty()) {
      std::string err;
      c.cond = Condition::parse(rule.condition, err);
      if (c.cond && rule.implicit) c.cond->mark_implicit();
      if (!c.cond) {
        c.valid = false;
        warnings_.push_back("rule '" + rule.name + "': cannot parse condition (" + err + "); rule ignored");
      }
    }
    if (c.cond) {
      if (const auto unsupported = c.cond->unsupported(); !unsupported.empty()) {
        c.valid = false;
        warnings_.push_back("rule '" + rule.name + "': condition uses " + unsupported +
                            ", which TraceMaker does not evaluate; rule not applied");
      } else if (const auto unevaluated = c.cond->unevaluated(); !unevaluated.empty()) {
        warnings_.push_back("rule '" + rule.name + "': condition uses " + unevaluated +
                            ", which KiCad evaluates and TraceMaker does not: it is taken as false, and a disallow never "
                            "fires through it");
      }
    }
    c.positional = c.cond && c.cond->references({"insideArea", "intersectsArea", "enclosedByArea", "memberOfFootprint",
                                               "intersectsCourtyard", "intersectsFrontCourtyard", "intersectsBackCourtyard",
                                               "Reference", "Pad_Type", "Pad_Number", "Pin_Name", "Width", "Size_X", "Size_Y", "Position_X",
                                               "Position_Y"});
    const bool nets_seen = c.cond && c.cond->references({"NetName", "Net", "NetClass", "inDiffPair", "hasNetclass", kImplicitExactNetclass});
    // The per-class cache judges a lattice point with one net of the class standing in for all of them (as a
    // track, or as a via for via codes), so a clearance rule is cached unless its condition tells nets of one
    // class apart.
    const bool net_seen = c.cond && c.cond->references({"NetName", "Net", "inDiffPair"});
    for (const auto& k : rule.constraints) {
      if (k.type == "clearance" && k.min) max_clearance_ = std::max(max_clearance_, *k.min);
      if (k.type == "physical_hole_clearance" && k.min && c.valid) max_physical_hole_ = std::max(max_physical_hole_, *k.min);
      if (k.type == "physical_clearance" && k.min && c.valid && rule.severity != "ignore") max_physical_ = std::max(max_physical_, *k.min);
      if (k.type == "hole_clearance" && k.min && c.valid && *k.min > r_.minimums.hole_clearance) {
        router_hole_ = std::max(router_hole_, *k.min);
        if (c.cond || !rule.layer.empty()) {
          char mm[32];
          std::snprintf(mm, sizeof mm, "%.3f", static_cast<double>(*k.min) / 1e6);
          warnings_.push_back("rule '" + rule.name + "': the router keeps its hole clearance (" + mm +
                              " mm) round every hole, not only where the rule applies (the DRC checks it as written)");
        }
      }
      if (k.type == "hole_to_hole" && k.min && c.valid && rule.severity != "ignore" && *k.min > router_h2h_) {
        router_h2h_ = *k.min;
        if (c.cond || !rule.layer.empty()) {
          char mm[32];
          std::snprintf(mm, sizeof mm, "%.3f", static_cast<double>(*k.min) / 1e6);
          warnings_.push_back("rule '" + rule.name + "': the router keeps its hole to hole distance (" + mm +
                              " mm) round every new via's hole, not only where the rule applies (the DRC checks it as written)");
        }
      }
      // Exact checks only where the cache could judge differently. Rules that are not applied (unreadable
      // conditions) and constraints the router does not read per point (sizes, hole and edge minimums, silk,
      // text, length, and KiCad's own tuning-profile width and gap rules, doc 05 §58) are the same either way (D139).
      if (c.valid && ((k.type == "clearance" && net_seen) || ((k.type == "physical_hole_clearance" || k.type == "physical_clearance") && nets_seen)))
        needs_exact_ = true;
      if (k.type != "disallow" || !c.valid) continue;
      for (const auto& w : k.items) {
        const std::uint16_t bit = w == "track" ? kTrack : w == "via" ? kVia : w == "through_via" ? kThroughVia : w == "micro_via" ? kMicroVia
                                  : w == "blind_via" ? kBlindVia : w == "buried_via" ? kBuriedVia : w == "pad" ? kPad : w == "zone" ? kZone
                                  : w == "graphic" ? kGraphic : 0;
        if (!bit) warnings_.push_back("rule '" + rule.name + "': disallow " + w + " is not checked by TraceMaker (KiCad's DRC still reports it)");
        c.words |= bit;
      }
    }
    // Position, size and footprint conditions are evaluated on each new track and via (probe_disallowed).
    if (c.positional && (c.words & kRouted)) positional_disallow_ = true;
    if (c.valid && c.cond && c.cond->references({"NetClass", "hasNetclass", "hasExactNetclass", kImplicitExactNetclass})) class_names_seen_ = true;
    rules_.push_back(std::move(c));
  }
  if (std::any_of(rules_.begin(), rules_.end(), [](const Compiled& c) {
        return c.valid && c.cond && c.cond->references({"intersectsCourtyard", "intersectsFrontCourtyard", "intersectsBackCourtyard"});
      })) {
    courtyards_ = build_courtyards(b_);
    // Rule 6: a courtyard that could not be read never matches, which must not pass in silence (KiCad reports
    // such footprints as malformed courtyards).
    std::string names;
    int unreadable = 0;
    for (const auto& entry : courtyards_.entries)
      for (int side = 0; side < 2; ++side) {
        if (!entry.sides[static_cast<std::size_t>(side)].unreadable) continue;
        if (++unreadable <= 5) names += (names.empty() ? "" : ", ") + entry.reference + (side == 0 ? " (F.CrtYd)" : " (B.CrtYd)");
      }
    if (unreadable > 0)
      warnings_.push_back("courtyard outline of " + names + (unreadable > 5 ? " and " + std::to_string(unreadable - 5) + " more" : "") +
                          " is not a closed outline TraceMaker can read (open, self-crossing or with a Bezier curve); "
                          "courtyard rule conditions do not match there");
  }
  zone_box_.reserve(b_.zones.size());
  for (const auto& z : b_.zones) {
    geom::Box box;
    for (const auto& ring : z.outline)
      for (const auto& p : ring) box.add(p);
    zone_box_.push_back(box);
  }
  for (auto& c : rules_)
    if (c.valid && c.cond) c.cond->bind(b_, courtyards_);
  // A condition that reads nothing but the items' types (JLCPCB's "A.Type != 'Zone' && B.Type != 'Zone'") is a function of the two
  // kinds alone: it is evaluated once per pair of kinds here, and custom_min reads the table. The router asks the clearance of every
  // item near every probe, and evaluating such a condition each time made the coupled pair searches half as fast again (issue #53).
  for (auto& c : rules_) {
    if (!c.valid || !c.cond || !c.cond->references_only({"Type"})) continue;
    std::array<CopperItem, kKinds> dummy;
    for (int k = 0; k < kKinds; ++k) dummy[static_cast<std::size_t>(k)].kind = static_cast<ItemKind>(k);
    for (int ka = 0; ka < kKinds; ++ka)
      for (int kb = 0; kb <= kKinds; ++kb) {
        EvalCtx ctx{this, &dummy[static_cast<std::size_t>(ka)], kb < kKinds ? &dummy[static_cast<std::size_t>(kb)] : nullptr, -1};
        c.by_kind[static_cast<std::size_t>(ka * (kKinds + 1) + kb)] = c.cond->eval(ctx) ? 1 : 0;
      }
    c.kind_only = true;
  }
  for (const auto& c : r_.classes) max_clearance_ = std::max(max_clearance_, c.clearance);
  // Per-net caches: net class and diff-pair partner (string matching is far too slow for inner loops).
  net_class_.resize(b_.nets.size());
  net_classes_.resize(b_.nets.size());
  dp_partner_.assign(b_.nets.size(), 0);
  dp_positive_.assign(b_.nets.size(), 0);
  dp_base_.assign(b_.nets.size(), {});
  std::map<std::string, model::NetId> by_name;
  for (const auto& n : b_.nets) by_name[n.name] = n.id;
  for (const auto& n : b_.nets) {
    net_class_[static_cast<std::size_t>(n.id)] = &r_.class_for(n.name);
    net_classes_[static_cast<std::size_t>(n.id)] = r_.classes_of(n.name);
    if (n.id == 0) continue;
    auto dp = match_dp_suffix(n.name);
    if (dp.polarity == 0) continue;
    if (auto it = by_name.find(dp.complement); it != by_name.end() && it->second != 0) {
      dp_partner_[static_cast<std::size_t>(n.id)] = it->second;
      dp_positive_[static_cast<std::size_t>(n.id)] = dp.polarity > 0;
      dp_base_[static_cast<std::size_t>(n.id)] = std::move(dp.base);
    }
  }
  for (const auto& rule : r_.custom)
    for (const auto& k : rule.constraints)
      if (k.type == "clearance") any_custom_clearance_ = true;
  // Precompute flat per-net clearance + diff-pair partner and local-override flags for inline clearance().
  const int nl_fast = b_.copper_count();
  net_fast_.resize(b_.nets.size());
  for (std::size_t n = 0; n < b_.nets.size(); ++n) {
    const Coord nc_clr = net_class_[n] ? net_class_[n]->clearance : r_.default_class().clearance;
    net_fast_[n] = {std::max(nc_clr, r_.minimums.clearance), dp_partner_[n]};
    if (dp_partner_[n] != 0) any_dp_ = true;
  }
  for (const auto& p : b_.pads) {
    if (p.clearance >= 0) {
      any_pad_local_ = true;
      break;
    }
  }
  if (!any_pad_local_) {
    for (const auto& fp : b_.footprints) {
      if (fp.clearance >= 0) {
        any_pad_local_ = true;
        break;
      }
    }
  }
  if (any_custom_clearance_) {
    for (std::size_t ri = 0; ri < rules_.size(); ++ri) {
      const auto& c = rules_[ri];
      if (!c.valid) continue;
      const model::Constraint* k = nullptr;
      for (const auto& x : c.rule->constraints)
        if (x.type == "clearance" && x.min) k = &x;
      if (!k) continue;
      model::LayerMask lmask = 0;
      for (int l = 0; l < nl_fast; ++l)
        if (layer_matches(c.rule->layer, l)) lmask |= model::layer_bit(l);
      clearance_rules_.push_back({ri, *k->min, lmask});
    }
  }
  fast_clearance_ = !any_custom_clearance_ && !zone_overrides_;
  for (const auto& p : b_.pads) max_clearance_ = std::max(max_clearance_, p.clearance);
  max_clearance_ = std::max({max_clearance_, r_.minimums.clearance, r_.minimums.copper_edge_clearance, r_.minimums.hole_clearance,
                             r_.minimums.hole_to_hole});
  // edge_clearance rules that can hold for a new track or via raise the router's edge clearance; one that only selects zones, pads or
  // graphics leaves it alone. A track or via of each net is asked on each layer; a positional condition is assumed to hold.
  for (const auto& c : rules_) {
    if (!c.valid || c.rule->severity == "ignore") continue;
    Coord ec = -1;
    for (const auto& k : c.rule->constraints)
      if (k.type == "edge_clearance" && k.min) ec = *k.min;
    if (ec <= router_edge_) continue;
    bool hits = !c.cond || c.positional, all = !c.cond;  // `all`: it holds for every track and via of every net, on every layer
    const int nl = b_.copper_count();
    const model::LayerMask span = nl >= 64 ? ~model::LayerMask{0} : (model::LayerMask{1} << nl) - 1;
    CopperItem probe;
    if (c.cond && !c.positional) {
      all = true;
      for (const ItemKind kind : {ItemKind::Track, ItemKind::Via})
        for (std::size_t n = 0; n < b_.nets.size(); ++n)
          for (int l = 0; l < nl; ++l) {
            probe.kind = kind;
            probe.net = static_cast<model::NetId>(n);
            probe.layers = kind == ItemKind::Via ? span : model::layer_bit(l);
            EvalCtx ctx{this, &probe, nullptr, l};
            const bool h = layer_matches(c.rule->layer, l) && c.cond->eval(ctx);
            hits = hits || h;
            all = all && h;
          }
    }
    if (!hits) continue;
    router_edge_ = ec;
    if (!all || !c.rule->layer.empty()) {
      char mm[32];
      std::snprintf(mm, sizeof mm, "%.3f", static_cast<double>(ec) / 1e6);
      warnings_.push_back("rule '" + c.rule->name + "': the router keeps its edge clearance (" + mm +
                          " mm) for every new track and via, not only where the rule applies (the DRC checks it as written)");
    }
  }
  max_clearance_ = std::max({max_clearance_, router_h2h_, router_edge_});
  max_clearance_ += std::max<Coord>(r_.via_clearance_extra, 0);
  // physical_clearance holds whatever the nets, so a rule that matches a track and a pad, or two tracks, of one net is broken by
  // every connection (KiCad's DRC reports each). The router cannot keep it there and keeps it everywhere else; say so.
  for (const auto& c : rules_) {
    if (!c.valid || c.rule->severity == "ignore" ||
        std::none_of(c.rule->constraints.begin(), c.rule->constraints.end(), [](const auto& k) { return k.type == "physical_clearance" && k.min; }))
      continue;
    bool hits = c.positional;  // position, size or footprint: not decidable without the items, so assume it can
    CopperItem track, other;
    track.kind = ItemKind::Track;
    for (std::size_t n = 1; n < b_.nets.size() && !hits; ++n)
      for (const ItemKind k : {ItemKind::Pad, ItemKind::Track})
        for (int l = 0; l < b_.copper_count() && !hits; ++l) {
          if (!layer_matches(c.rule->layer, l)) continue;
          track.net = other.net = static_cast<model::NetId>(n);
          track.layers = other.layers = model::layer_bit(l);
          other.kind = k;
          EvalCtx ab{this, &track, &other, l}, ba{this, &other, &track, l};
          hits = !c.cond || c.cond->eval(ab) || c.cond->eval(ba);
        }
    if (hits)
      warnings_.push_back("rule '" + c.rule->name + "': physical_clearance between a track and a pad or track of its own net is broken by "
                          "every connection; the router keeps it everywhere else (KiCad's DRC reports each contact)");
  }
}

RuleEngine::~RuleEngine() = default;

void RuleEngine::use_zone_clearance_overrides() {
  zone_overrides_ = true;
  fast_clearance_ = false;
  for (const auto& z : b_.zones)
    if (!z.rule_area) max_clearance_ = std::max(max_clearance_, z.clearance);
}

const model::NetClass& RuleEngine::netclass(const CopperItem& it) const {
  const auto i = static_cast<std::size_t>(it.net);
  if (i < net_class_.size()) return *net_class_[i];
  return r_.class_for(b_.nets[i].name);
}

bool RuleEngine::layer_matches(const std::string& sel, int layer) const {
  if (sel.empty() || layer < 0) return true;
  const int last = b_.copper_count() - 1;
  if (sel == "outer") return layer == 0 || layer == last;
  if (sel == "inner") return layer > 0 && layer < last;
  return b_.copper_index(sel) == layer;
}

std::optional<Coord> RuleEngine::custom_min(const char* type, const CopperItem* a, const CopperItem* b, int layer,
                                            const model::CustomRule** rule) const {
  std::optional<Coord> out;
  for (const auto& c : rules_) {
    if (!c.valid || !layer_matches(c.rule->layer, layer)) continue;
    const model::Constraint* k = nullptr;
    for (const auto& x : c.rule->constraints)
      if (x.type == type && x.min) k = &x;
    if (!k) continue;
    bool match = true;
    if (c.cond && c.kind_only && kind_tables_ && a) {
      match = c.by_kind[kind_slot(a, b)] || (b && c.by_kind[kind_slot(b, a)]);
    } else if (c.cond) {
      EvalCtx ctx{this, a, b, layer};
      match = c.cond->eval(ctx);
      if (!match && b) {
        EvalCtx ctx2{this, b, a, layer};
        match = c.cond->eval(ctx2);
      }
    }
    if (match) {  // later rules take precedence
      out = *k->min;
      if (rule) *rule = c.rule;
    }
  }
  return out;
}

std::pair<std::optional<Coord>, std::optional<Coord>> RuleEngine::length_constraint(model::NetId net) const {
  std::pair<std::optional<Coord>, std::optional<Coord>> out;
  CopperItem probe;
  probe.kind = ItemKind::Track;
  probe.net = net;
  probe.layers = ~model::LayerMask{0};
  for (const auto& c : rules_) {
    if (!c.valid) continue;
    const model::Constraint* k = nullptr;
    for (const auto& x : c.rule->constraints)
      if (x.type == "length") k = &x;
    if (!k) continue;
    if (c.cond) {
      EvalCtx ctx{this, &probe, nullptr, -1};
      if (!c.cond->eval(ctx)) continue;
    }
    // Later rules take precedence. A delay (ps) is not a length, and the router does not tune delays (doc 05 §59).
    out = k->time ? std::pair<std::optional<Coord>, std::optional<Coord>>{} : std::pair{k->min, k->max};
  }
  return out;
}

std::optional<Coord> RuleEngine::skew_constraint(model::NetId net) const {
  std::optional<Coord> out;
  CopperItem probe;
  probe.kind = ItemKind::Track;
  probe.net = net;
  probe.layers = ~model::LayerMask{0};
  for (const auto& c : rules_) {
    if (!c.valid) continue;
    const model::Constraint* k = nullptr;
    for (const auto& x : c.rule->constraints)
      if (x.type == "skew" && x.max) k = &x;
    if (!k) continue;
    if (c.cond) {
      EvalCtx ctx{this, &probe, nullptr, -1};
      if (!c.cond->eval(ctx)) continue;
    }
    out = k->time ? std::nullopt : k->max;  // a skew in ps is a delay (see length_constraint)
  }
  return out;
}

std::optional<model::Constraint> RuleEngine::net_constraint(model::NetId net, const std::string& type) const {
  std::optional<model::Constraint> out;
  CopperItem probe;
  probe.kind = ItemKind::Track;
  probe.net = net;
  probe.layers = ~model::LayerMask{0};
  for (const auto& c : rules_) {
    if (!c.valid) continue;
    const model::Constraint* k = nullptr;
    for (const auto& x : c.rule->constraints)
      if (x.type == type) k = &x;
    if (!k) continue;
    if (c.cond) {
      EvalCtx ctx{this, &probe, nullptr, -1};
      if (!c.cond->eval(ctx)) continue;
    }
    out = *k;  // later rules take precedence
  }
  return out;
}

int RuleEngine::last_rule_with(const CopperItem& it, int layer, const std::string& type) const {
  int out = -1;
  for (std::size_t i = 0; i < rules_.size(); ++i) {
    const auto& c = rules_[i];
    if (!c.valid || !layer_matches(c.rule->layer, layer)) continue;
    if (std::none_of(c.rule->constraints.begin(), c.rule->constraints.end(), [&](const model::Constraint& x) { return x.type == type; })) continue;
    if (c.cond) {
      EvalCtx ctx{this, &it, nullptr, layer};
      if (!c.cond->eval(ctx)) continue;
    }
    out = static_cast<int>(i);
  }
  return out;
}

int RuleEngine::net_rule_with(model::NetId net, const std::string& type) const {
  CopperItem probe;
  probe.kind = ItemKind::Track;
  probe.net = net;
  probe.layers = ~model::LayerMask{0};
  return last_rule_with(probe, -1, type);
}

// KiCad's disallow item keywords (DRC_RULES_PARSER): "via" covers every via type. `words` holds the rule's
// keyword bits. `via_type`: the type of a via that is not on the board yet (a router probe); `span`: its
// layers are known (`it.layers`), so blind and buried vias can be told apart.
bool RuleEngine::words_match(std::uint16_t words, const CopperItem& it, const model::ViaType* via_type, bool span) const {
  switch (it.kind) {
    case ItemKind::Track:
    case ItemKind::Arc: return words & kTrack;
    case ItemKind::Pad: return words & kPad;
    case ItemKind::Zone: return words & kZone;
    case ItemKind::Graphic: return words & kGraphic;
    case ItemKind::Via: {
      if (words & kVia) return true;
      const auto type = via_type ? *via_type : it.index >= 0 ? b_.vias[static_cast<std::size_t>(it.index)].type : model::ViaType::Through;
      if (type == model::ViaType::Through) return words & kThroughVia;
      if (type == model::ViaType::Micro) return words & kMicroVia;
      int top = 0, bottom = 0;
      if (it.index >= 0 && !via_type) {
        top = b_.vias[static_cast<std::size_t>(it.index)].layer_top;
        bottom = b_.vias[static_cast<std::size_t>(it.index)].layer_bottom;
      } else if (span && it.layers) {
        top = std::countr_zero(it.layers);
        bottom = 63 - std::countl_zero(it.layers);
      } else {
        return words & (kBlindVia | kBuriedVia);  // no span yet: either keyword forbids the via (conservative)
      }
      const bool top_outer = top == 0, bottom_outer = bottom == b_.copper_count() - 1;
      return ((words & kBlindVia) && top_outer != bottom_outer) || ((words & kBuriedVia) && !top_outer && !bottom_outer);
    }
  }
  return false;
}

bool RuleEngine::disallow_hit(const Compiled& c, const CopperItem& it, int layer, const model::ViaType* via_type, bool span) const {
  if (!c.valid || !layer_matches(c.rule->layer, layer) || !words_match(c.words, it, via_type, span)) return false;
  if (!c.cond) return true;
  EvalCtx ctx{this, &it, nullptr, layer};
  return c.cond->eval(ctx) && !ctx.unknown;  // an unsupported property never makes a rule fire
}

std::optional<std::string> RuleEngine::disallowed(const CopperItem& it, int layer) const {
  std::optional<std::string> out;
  for (const auto& c : rules_)
    if (disallow_hit(c, it, layer)) {
      if (c.rule->severity == "ignore") out.reset();
      else out = c.rule->name;
    }
  return out;
}

bool RuleEngine::probe_disallowed(const CopperItem& it, model::ViaType type) const {
  const model::ViaType* vt = it.kind == ItemKind::Via ? &type : nullptr;
  for (model::LayerMask m = it.layers; m; m &= m - 1) {
    const int l = std::countr_zero(m);
    bool hit = false;
    for (const auto& c : rules_)  // in file order: the last matching rule decides, as in disallowed()
      if (disallow_hit(c, it, l, vt, true)) hit = c.rule->severity != "ignore";
    if (hit) return true;
  }
  return false;
}

bool RuleEngine::track_allowed(model::NetId net, int layer) const {
  CopperItem probe;
  probe.kind = ItemKind::Track;
  probe.net = net;
  probe.layers = model::layer_bit(layer);
  bool allowed = true;
  for (const auto& c : rules_)
    if (!c.positional && disallow_hit(c, probe, layer)) allowed = c.rule->severity == "ignore";
  return allowed;
}

bool RuleEngine::via_allowed(model::NetId net, model::ViaType type) const {
  // The probe is on every copper layer: where a blind, buried or micro via will sit is not known here, so a rule
  // limited to some layers counts for all of them (conservative).
  CopperItem probe;
  probe.kind = ItemKind::Via;
  probe.net = net;
  for (int l = 0; l < b_.copper_count(); ++l) probe.layers |= model::layer_bit(l);
  for (int l = 0; l < b_.copper_count(); ++l) {
    bool allowed = true;
    for (const auto& c : rules_)
      if (!c.positional && disallow_hit(c, probe, l, &type)) allowed = c.rule->severity == "ignore";
    if (!allowed) return false;
  }
  return true;
}

Coord RuleEngine::physical_hole_clearance(const CopperItem* hole_owner, const CopperItem& other, int layer) const {
  if (max_physical_hole_ <= 0) return -1;
  return custom_min("physical_hole_clearance", hole_owner, &other, layer).value_or(-1);
}

Coord RuleEngine::physical_clearance(const CopperItem& a, const CopperItem& b, int layer, const model::CustomRule** rule) const {
  if (max_physical_ <= 0) return -1;
  const model::CustomRule* r = nullptr;
  const auto v = custom_min("physical_clearance", &a, &b, layer, &r);
  if (!v || r->severity == "ignore") return -1;  // KiCad: the last matching rule decides, and an ignored one tests nothing
  if (rule) *rule = r;
  return *v;
}

bool RuleEngine::via_rule_hits_own_tracks(model::NetId net) const {
  if (max_physical_hole_ <= 0 && max_physical_ <= 0) return false;
  CopperItem via, track;
  via.kind = ItemKind::Via;
  track.kind = ItemKind::Track;
  via.net = track.net = net;
  for (int l = 0; l < b_.copper_count(); ++l) via.layers |= model::layer_bit(l);
  for (int l = 0; l < b_.copper_count(); ++l) {
    track.layers = model::layer_bit(l);
    if (physical_hole_clearance(&via, track, l) > 0 || physical_clearance(via, track, l) > 0) return true;
  }
  return false;
}

bool RuleEngine::coupled_diff_pair(model::NetId a, model::NetId b) const {
  if (a == 0 || b == 0 || a == b) return false;
  if (static_cast<std::size_t>(a) < dp_partner_.size()) return dp_partner_[static_cast<std::size_t>(a)] == b;
  return match_dp_suffix(b_.nets[static_cast<std::size_t>(a)].name).complement == b_.nets[static_cast<std::size_t>(b)].name;
}

Coord RuleEngine::clearance_rules(const CopperItem& a, const CopperItem& b, int layer) const {
  // KiCad 10.0.6's order (DRC_ENGINE::EvalRules): a local override (pad, then footprint; the larger of the two items') wins over
  // everything but the board minimum (verified on tinytapeout-demo: U6 footprint 0.18 mm vs GND class 0.23 mm). Then the custom
  // rules: the one that applies is final, below the board minimum too (vme-wren: 0.1 mm under the FPGA, 0.125 mm minimum). Only
  // the net-class value is raised by a zone's own clearance and floored at the board minimum.
  auto local = [&](const CopperItem& it) -> Coord {
    if (it.kind != ItemKind::Pad) return -1;
    const auto& pad = b_.pads[static_cast<std::size_t>(it.index)];
    if (pad.clearance >= 0) return pad.clearance;
    return b_.footprints[static_cast<std::size_t>(pad.footprint)].clearance;
  };
  const Coord la = local(a), lb = local(b);
  if (la >= 0 || lb >= 0) return std::max(std::max(la, lb), r_.minimums.clearance);
  if (any_custom_clearance_ && !clearance_rules_.empty()) {
    std::optional<Coord> out;
    const model::LayerMask lbit = layer >= 0 ? model::layer_bit(layer) : ~model::LayerMask{0};
    for (const auto& cr : clearance_rules_) {
      if (layer >= 0 && !(cr.layers & lbit)) continue;
      const auto& c = rules_[cr.rule_idx];
      bool match = true;
      if (c.cond && c.kind_only && kind_tables_) {
        match = c.by_kind[kind_slot(&a, &b)] || c.by_kind[kind_slot(&b, &a)];
      } else if (c.cond) {
        EvalCtx ctx{this, &a, &b, layer};
        match = c.cond->eval(ctx);
        if (!match) {
          EvalCtx ctx2{this, &b, &a, layer};
          match = c.cond->eval(ctx2);
        }
      }
      if (match) out = cr.min_val;
    }
    if (out) return *out;
  }
  Coord req = std::max(netclass(a).clearance, netclass(b).clearance);
  // KiCad's implicit diff-pair rule: between the two halves of a coupled pair, the class's diff-pair gap
  // replaces the clearance (verified on CM5_MINIMA_3: PCIe P/N at 0.177 mm under a 0.2 mm class clearance).
  // Observed: the smaller of clearance and diff-pair gap applies (0.154 gap passes under a 0.2 class; 0.2 mm
  // pads pass under a 0.25 gap).
  if (coupled_diff_pair(a.net, b.net)) {
    req = std::min(req, netclass(a).diff_pair_gap);
    auto track = [](const CopperItem& it) { return it.kind == ItemKind::Track || it.kind == ItemKind::Arc; };
    if (const Coord g = netclass(a).tuning_pair_gap; g > 0 && track(a) && track(b)) req = std::min(req, g);
  }
  // A copper zone's own clearance is a local clearance: the larger of it and the net-class value applies (KiCad names it
  // "zone clearance").
  if (zone_overrides_)
    for (const CopperItem* z : {&a, &b})
      if (z->kind == ItemKind::Zone) req = std::max(req, b_.zones[static_cast<std::size_t>(z->index)].clearance);
  // The board minimum is a floor here (multichannel_mixer: 0.3 mm minimum over a 0.2 mm class).
  return std::max(req, r_.minimums.clearance);
}

// A custom rule replaces the board minimum here as well: it is the board setup's implicit rule, which any custom rule overrides.
Coord RuleEngine::hole_clearance(const CopperItem* owner, const CopperItem& other, int layer) const {
  if (auto c = custom_min("hole_clearance", owner, &other, layer)) return *c;
  return r_.minimums.hole_clearance;
}

Coord RuleEngine::hole_to_hole(const CopperItem* a, const CopperItem* b) const {
  if (auto c = custom_min("hole_to_hole", a, b, -1)) return *c;
  return r_.minimums.hole_to_hole;
}

Coord RuleEngine::edge_clearance(const CopperItem& a, int layer) const {
  Coord req = r_.minimums.copper_edge_clearance;
  if (auto c = custom_min("edge_clearance", &a, nullptr, layer)) req = *c;
  return req;
}

std::pair<Coord, Coord> RuleEngine::track_width(const CopperItem& t, int layer) const {
  Coord mn = r_.minimums.track_width, mx = 0;
  if (auto c = custom_min("track_width", &t, nullptr, layer)) mn = *c;
  // The maximum of the last matching rule with a track_width constraint (later rules take precedence, as KiCad
  // resolves it); a rule without `max` there means no upper limit.
  for (const auto& c : rules_) {
    if (!c.valid || !layer_matches(c.rule->layer, layer)) continue;
    const model::Constraint* k = nullptr;
    for (const auto& x : c.rule->constraints)
      if (x.type == "track_width") k = &x;
    if (!k) continue;
    if (c.cond) {
      EvalCtx ctx{this, &t, nullptr, layer};
      if (!c.cond->eval(ctx)) continue;
    }
    mx = k->max ? *k->max : 0;
  }
  return {mn, mx};
}

std::string RuleEngine::track_width_severity(const CopperItem& t, int layer) const {
  std::string out;
  for (const auto& c : rules_) {
    if (!c.valid || !layer_matches(c.rule->layer, layer)) continue;
    if (std::none_of(c.rule->constraints.begin(), c.rule->constraints.end(), [](const auto& x) { return x.type == "track_width"; })) continue;
    if (c.cond) {
      EvalCtx ctx{this, &t, nullptr, layer};
      if (!c.cond->eval(ctx)) continue;
    }
    out = c.rule->severity;
  }
  return out;
}

Coord RuleEngine::via_diameter_min(const CopperItem& v) const {
  Coord req = r_.minimums.via_diameter;
  if (auto c = custom_min("via_diameter", &v, nullptr, -1)) req = *c;
  return req;
}

Coord RuleEngine::annular_width_min(const CopperItem& v) const {
  Coord req = r_.minimums.via_annular_width;
  if (auto c = custom_min("annular_width", &v, nullptr, -1)) req = *c;
  return req;
}

Coord RuleEngine::hole_size_min(const CopperItem* owner) const {
  Coord req = r_.minimums.through_hole_diameter;
  if (auto c = custom_min("hole_size", owner, nullptr, -1)) req = *c;
  return req;
}

}  // namespace tmk::drc
