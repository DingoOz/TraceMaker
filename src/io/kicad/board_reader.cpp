// SPDX-License-Identifier: GPL-3.0-or-later
#include "io/kicad/board_reader.hpp"

#include "geom/shape.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <numbers>
#include <set>
#include <stdexcept>

namespace tmk::io {
namespace {

using model::Board;
using model::LayerMask;
using model::NetId;
using sexpr::Document;
using sexpr::kNoNode;
using sexpr::NodeId;

class Reader {
 public:
  explicit Reader(const Document& d) : d_(d) {}

  Board run() {
    const NodeId root = d_.root();
    if (d_.head(root) != "kicad_pcb") throw std::runtime_error("not a kicad_pcb file");
    if (NodeId v = d_.find(root, "version"); v != kNoNode) b_.version = static_cast<std::int64_t>(d_.number_at(v, 1).value_or(0));
    if (NodeId g = d_.find(root, "generator"); g != kNoNode) b_.generator = d_.str_at(g, 1);
    if (NodeId g = d_.find(root, "general"); g != kNoNode)
      if (NodeId t = d_.find(g, "thickness"); t != kNoNode) b_.thickness = d_.nm_at(t, 1).value_or(b_.thickness);
    read_layers(d_.find(root, "layers"));
    if (NodeId setup = d_.find(root, "setup"); setup != kNoNode) {
      b_.pad_to_mask_clearance = child_nm(setup, "pad_to_mask_clearance", 0);
      if (NodeId t = d_.find(setup, "tenting"); t != kNoNode) b_.vias_tented = has_symbol(t, "front") || has_symbol(t, "back");
      if (NodeId st = d_.find(setup, "stackup"); st != kNoNode) read_stackup(st);
    }
    b_.nets.push_back(model::Net{0, "", 0});
    b_.net_index[""] = 0;
    const auto table = d_.find_all(root, "net");
    b_.named_nets = table.empty();
    for (NodeId n : table) {
      const int num = static_cast<int>(d_.number_at(n, 1).value_or(-1));
      const std::string name = d_.str_at(n, 2);
      if (num == 0) {
        b_.nets[0].file_number = 0;
        continue;
      }
      const NetId id = intern_net(name);
      b_.nets[static_cast<std::size_t>(id)].file_number = num;
      by_number_[num] = id;
    }
    for (NodeId c : d_.children(root)) {
      if (!d_.is_list(c)) continue;
      const std::string_view h = d_.head(c);
      if (h == "footprint" || h == "module") read_footprint(c);
      else if (h == "segment") read_segment(c);
      else if (h == "arc") read_arc(c);
      else if (h == "via") read_via(c);
      else if (h == "zone") read_zone(c, -1);
      else if (h.starts_with("gr_") && h != "gr_text" && h != "gr_text_box") read_graphic(c, -1, Point{}, 0, false);
      else if (h == "gr_text") read_text(c, -1, Point{}, 0);
    }
    mark_tuning_patterns(root);
    return std::move(b_);
  }

 private:
  using Point = model::Point;

  // ---------- helpers ----------
  Point xy(NodeId n, std::size_t i = 1) const {
    return Point{d_.nm_at(n, i).value_or(0), d_.nm_at(n, i + 1).value_or(0)};
  }
  Point child_xy(NodeId n, std::string_view name) const {
    const NodeId c = d_.find(n, name);
    return c == kNoNode ? Point{} : xy(c);
  }
  Coord child_nm(NodeId n, std::string_view name, Coord def = 0) const {
    const NodeId c = d_.find(n, name);
    return c == kNoNode ? def : d_.nm_at(c, 1).value_or(def);
  }
  bool has_symbol(NodeId list, std::string_view sym) const {
    for (NodeId c : d_.children(list))
      if (!d_.is_list(c) && d_.node(c).kind == sexpr::Kind::Symbol && d_.raw(c) == sym) return true;
    return false;
  }
  model::ZoneConnect zone_connect(NodeId zc) const {
    const int v = static_cast<int>(d_.number_at(zc, 1).value_or(-1));
    return v >= 0 && v <= 3 ? static_cast<model::ZoneConnect>(v) : model::ZoneConnect::Inherited;
  }
  bool yes(NodeId list, std::string_view name) const {
    // (name yes) / (name) / bare symbol `name`
    const NodeId c = d_.find(list, name);
    if (c != kNoNode) {
      const std::string v = d_.str_at(c, 1);
      return v.empty() || v == "yes" || v == "true";
    }
    return has_symbol(list, name);
  }

  // (stackup (layer "F.Cu" (type "copper") (thickness 0.035)) (layer "dielectric 1" (type "core") (thickness 0.1 locked)
  //  (material "FR4") (epsilon_r 4.5) (loss_tangent 0.02) addsublayer (thickness 0.1) ...) ... (copper_finish "ENIG"))
  // Read-only: the block is never rewritten (rule 8). Copper layers are mapped to stack indices after the layer table.
  void read_stackup(NodeId st) {
    model::Stackup& s = b_.stackup;
    s.present = true;
    for (NodeId c : d_.children(st)) {
      if (!d_.is_list(c)) continue;
      const std::string_view h = d_.head(c);
      if (h == "copper_finish") s.copper_finish = d_.str_at(c, 1);
      else if (h == "dielectric_constraints") s.dielectric_constraints = d_.str_at(c, 1) == "yes";
      else if (h == "layer") s.layers.push_back(read_stackup_layer(c));
    }
  }

  model::StackupLayer read_stackup_layer(NodeId n) {
    model::StackupLayer l;
    l.name = d_.str_at(n, 1);
    if (NodeId t = d_.find(n, "type"); t != kNoNode) l.type = d_.str_at(t, 1);
    l.copper_index = l.type == "copper" ? b_.copper_index(l.name) : -1;
    if (l.type == "copper" && l.copper_index < 0)
      b_.warnings.push_back("stackup copper layer " + l.name + " is not in the layer table");
    // Sublayers: the children after each bare `addsublayer` symbol describe one more dielectric sheet.
    struct Sheet { Coord h = 0; double er = 0, tand = 0; bool has_er = false; std::string material; };
    std::vector<Sheet> sheets(1);
    for (NodeId c : d_.children(n)) {
      if (!d_.is_list(c)) {
        if (d_.node(c).kind == sexpr::Kind::Symbol && d_.raw(c) == "addsublayer") sheets.emplace_back();
        continue;
      }
      const std::string_view h = d_.head(c);
      Sheet& sh = sheets.back();
      if (h == "thickness") sh.h = d_.nm_at(c, 1).value_or(0);
      else if (h == "epsilon_r") {
        if (const auto v = d_.number_at(c, 1); v && *v > 0) {
          sh.er = *v;
          sh.has_er = true;
        }
      } else if (h == "loss_tangent") sh.tand = d_.number_at(c, 1).value_or(0);
      else if (h == "material") sh.material = d_.str_at(c, 1);
    }
    l.sublayers = static_cast<int>(sheets.size());
    l.material = sheets.front().material;
    l.epsilon_complete = true;
    double h_over_er = 0, tand_h = 0;
    for (const Sheet& sh : sheets) {
      l.thickness += sh.h;
      l.epsilon_complete = l.epsilon_complete && sh.has_er;
      if (sh.has_er) h_over_er += static_cast<double>(sh.h) / sh.er;
      tand_h += sh.tand * static_cast<double>(sh.h);
    }
    if (sheets.size() == 1) {
      l.epsilon_r = sheets.front().er;
      l.loss_tangent = sheets.front().tand;
    } else if (l.epsilon_complete && h_over_er > 0) {
      l.epsilon_r = static_cast<double>(l.thickness) / h_over_er;  // series combination (stackup.hpp)
      l.loss_tangent = l.thickness > 0 ? tand_h / static_cast<double>(l.thickness) : 0;
    }
    return l;
  }

  NetId intern_net(const std::string& name) {
    if (auto it = b_.net_index.find(name); it != b_.net_index.end()) return it->second;
    const NetId id = static_cast<NetId>(b_.nets.size());
    b_.nets.push_back(model::Net{id, name, -1});
    b_.net_index[name] = id;
    return id;
  }

  // (net 3) / (net 3 "name") / (net "name")
  NetId read_net(NodeId parent) {
    const NodeId n = d_.find(parent, "net");
    if (n == kNoNode) return 0;
    const NodeId a = d_.child(n, 1);
    if (a == kNoNode) return 0;
    if (d_.node(a).kind == sexpr::Kind::String) return intern_net(d_.str(a));
    const int num = static_cast<int>(d_.number_at(n, 1).value_or(0));
    if (num == 0) return 0;
    if (auto it = by_number_.find(num); it != by_number_.end()) return it->second;
    // Number not in the table: use the name if given.
    const std::string name = d_.str_at(n, 2);
    if (!name.empty()) return intern_net(name);
    b_.warnings.push_back("unknown net number " + std::to_string(num) + " at line " + std::to_string(d_.line_of(d_.node(n).begin)));
    return 0;
  }

  LayerMask expand_copper(const std::string& name) const {
    if (name == "*.Cu") {
      LayerMask m = 0;
      for (int i = 0; i < b_.copper_count(); ++i) m |= model::layer_bit(i);
      return m;
    }
    if (name == "F&B.Cu") return model::layer_bit(0) | model::layer_bit(b_.copper_count() - 1);
    const int idx = b_.copper_index(name);
    return idx >= 0 ? model::layer_bit(idx) : 0;
  }
  LayerMask layers_mask(NodeId list, std::vector<std::string>* names) const {
    LayerMask m = 0;
    for (std::size_t i = 1; i < d_.children(list).size(); ++i) {
      const std::string s = d_.str_at(list, i);
      if (names) names->push_back(s);
      m |= expand_copper(s);
    }
    return m;
  }

  // ---------- sections ----------
  void read_layers(NodeId layers) {
    if (layers == kNoNode) throw std::runtime_error("missing (layers) section");
    for (NodeId l : d_.children(layers)) {
      if (!d_.is_list(l)) continue;
      model::LayerDef def;
      def.ordinal = static_cast<int>(d_.number_at(l, 0).value_or(-1));  // entries are headed by the ordinal
      def.file_name = d_.str_at(l, 1);
      def.name = def.file_name;
      def.type = d_.str_at(l, 2);
      // Copper layers are identified by number (old boards may name them "Front"/"Back"). Numbering changed
      // in KiCad 9: F.Cu 0, B.Cu 2, In1 4, In2 6, … (before: F.Cu 0, In1..In30 = 1..30, B.Cu 31).
      const bool v9 = b_.version >= 20240108;
      // Only copper ordinals can be copper: even ones from KiCad 9 on, 0..31 before. KiCad 10 boards may give
      // user layers a copper type ("(39 "User.1" signal)" in multichannel_mixer); they are not copper.
      const bool copper_ordinal = v9 ? def.ordinal >= 0 && def.ordinal % 2 == 0 : def.ordinal >= 0 && def.ordinal <= 31;
      const bool copper_type = copper_ordinal && (def.type == "signal" || def.type == "power" || def.type == "mixed" || def.type == "jumper");
      // Old boards name copper layers freely ("Front", "Gnd.Cu", "Vcc.Cu" in PCBench neotron-32); the file name is
      // kept for lookups, the canonical name comes from the ordinal.
      const bool canonical = def.name == "F.Cu" || def.name == "B.Cu" ||
                             (def.name.starts_with("In") && def.name.ends_with(".Cu") && std::atoi(def.name.c_str() + 2) > 0);
      if (copper_type && !canonical) {
        if (def.ordinal == 0) def.name = "F.Cu";
        else if (v9 ? def.ordinal == 2 : def.ordinal == 31) def.name = "B.Cu";
        else def.name = "In" + std::to_string(v9 ? (def.ordinal - 2) / 2 : def.ordinal) + ".Cu";
      }
      def.user_name = d_.str_at(l, 3);
      b_.layers.push_back(def);
    }
    // Copper stack order: F.Cu, In1.Cu … InN.Cu, B.Cu.
    std::vector<std::pair<int, int>> cu;  // (rank, layer index)
    for (std::size_t i = 0; i < b_.layers.size(); ++i) {
      const std::string& n = b_.layers[i].name;
      if (!n.ends_with(".Cu")) continue;
      int rank;
      if (n == "F.Cu") rank = 0;
      else if (n == "B.Cu") rank = 1'000'000;
      else if (n.starts_with("In")) rank = std::atoi(n.c_str() + 2);
      else continue;
      cu.emplace_back(rank, static_cast<int>(i));
    }
    std::sort(cu.begin(), cu.end());
    for (std::size_t k = 0; k < cu.size(); ++k) {
      b_.copper.push_back(cu[k].second);
      b_.layers[static_cast<std::size_t>(cu[k].second)].copper_index = static_cast<int>(k);
    }
    if (b_.copper.size() > 64) throw std::runtime_error("more than 64 copper layers");
  }

  void read_footprint(NodeId f) {
    model::Footprint fp;
    fp.node = f;
    fp.lib_id = d_.str_at(f, 1);
    fp.locked = yes(f, "locked");
    // The last copper layer, by its name in this file (KiCad 5 boards may call it "Back").
    if (NodeId l = d_.find(f, "layer"); l != kNoNode) {
      const std::string ln = d_.str_at(l, 1);
      fp.back = ln == "B.Cu" || (b_.copper_count() > 1 && b_.copper_index(ln) == b_.copper_count() - 1);
    }
    // KiCad <= 10 writes (at X Y [ANGLE]); KiCad 11 (format >= 20261031) writes
    // (transform (translate X Y) (rotate ANGLE) (scale SX SY)).
    if (NodeId a = d_.find(f, "at"); a != kNoNode) {
      fp.pos = xy(a);
      fp.angle = d_.number_at(a, 3).value_or(0.0);
    } else if (NodeId tr = d_.find(f, "transform"); tr != kNoNode) {
      if (NodeId t = d_.find(tr, "translate"); t != kNoNode) fp.pos = xy(t);
      if (NodeId r = d_.find(tr, "rotate"); r != kNoNode) fp.angle = d_.number_at(r, 1).value_or(0.0);
      if (NodeId sc = d_.find(tr, "scale"); sc != kNoNode) {
        const double sx = d_.number_at(sc, 1).value_or(1.0);
        const double sy = d_.number_at(sc, 2).value_or(1.0);
        if (std::fabs(sx - 1.0) > 1e-6 || std::fabs(sy - 1.0) > 1e-6) {
          b_.warnings.push_back("footprint " + fp.lib_id + ": non-unit transform scale (" + std::to_string(sx) + ", " +
                                std::to_string(sy) + ") is not supported");
        }
      }
    }
    if (NodeId u = d_.find(f, "uuid"); u != kNoNode) fp.uuid = d_.str_at(u, 1);
    if (NodeId c = d_.find(f, "clearance"); c != kNoNode) fp.clearance = d_.nm_at(c, 1).value_or(-1);
    if (NodeId zc = d_.find(f, "zone_connect"); zc != kNoNode) fp.zone_connect = zone_connect(zc);
    if (NodeId mm = d_.find(f, "solder_mask_margin"); mm != kNoNode) fp.mask_margin = d_.nm_at(mm, 1).value_or(INT64_MIN);
    if (NodeId nt = d_.find(f, "net_tie_pad_groups"); nt != kNoNode)
      for (std::size_t i = 1; i < d_.children(nt).size(); ++i) {
        std::vector<std::string> g;
        std::string cur;
        for (char ch : d_.str_at(nt, i) + ",") {
          if (ch == ',' || ch == ' ') {
            if (!cur.empty()) g.push_back(cur);
            cur.clear();
          } else {
            cur += ch;
          }
        }
        if (g.size() > 1) fp.net_tie_groups.push_back(std::move(g));
      }
    for (NodeId p : d_.find_all(f, "property")) {
      const std::string key = d_.str_at(p, 1);
      fp.properties.emplace_back(key, d_.str_at(p, 2));
      if (key == "Reference") fp.reference = d_.str_at(p, 2);
      else if (key == "Value") fp.value = d_.str_at(p, 2);
      else if (key == "Description" && fp.description.empty()) fp.description = d_.str_at(p, 2);
    }
    if (NodeId de = d_.find(f, "descr"); de != kNoNode && fp.description.empty()) fp.description = d_.str_at(de, 1);
    if (NodeId tg = d_.find(f, "tags"); tg != kNoNode) fp.keywords = d_.str_at(tg, 1);
    for (NodeId t : d_.find_all(f, "fp_text")) {  // KiCad <= 7
      const std::string kind = d_.str_at(t, 1);
      if (kind == "reference" && fp.reference.empty()) fp.reference = d_.str_at(t, 2);
      if (kind == "value" && fp.value.empty()) fp.value = d_.str_at(t, 2);
    }
    if (NodeId at = d_.find(f, "attr"); at != kNoNode) {
      fp.attr_smd = has_symbol(at, "smd");
      fp.attr_through_hole = has_symbol(at, "through_hole");
      fp.board_only = has_symbol(at, "board_only");
      fp.exclude_from_pos = has_symbol(at, "exclude_from_pos_files");
      fp.exclude_from_bom = has_symbol(at, "exclude_from_bom");
      fp.allow_missing_courtyard = has_symbol(at, "allow_missing_courtyard");
      fp.dnp = has_symbol(at, "dnp");
    }
    if (NodeId dn = d_.find(f, "dnp"); dn != kNoNode) fp.dnp = yes(f, "dnp");
    const int fi = static_cast<int>(b_.footprints.size());
    b_.footprints.push_back(fp);
    for (NodeId c : d_.children(f)) {
      if (!d_.is_list(c)) continue;
      const std::string_view h = d_.head(c);
      if (h == "pad") read_pad(c, fi);
      else if (h.starts_with("fp_") && h != "fp_text" && h != "fp_text_box") read_graphic(c, fi, fp.pos, fp.angle, true);
      else if (h == "fp_text") read_text(c, fi, fp.pos, fp.angle);
      else if (h == "zone") read_zone(c, fi);
    }
  }

  void read_pad(NodeId p, int fi) {
    model::Footprint& fp = b_.footprints[static_cast<std::size_t>(fi)];
    model::Pad pad;
    pad.node = p;
    pad.footprint = fi;
    pad.number = d_.str_at(p, 1);
    const std::string type = d_.str_at(p, 2), shape = d_.str_at(p, 3);
    if (type == "thru_hole") pad.type = model::PadType::ThruHole;
    else if (type == "np_thru_hole") pad.type = model::PadType::NpThruHole;
    else if (type == "connect") pad.type = model::PadType::Connect;
    else pad.type = model::PadType::Smd;
    if (shape == "circle") pad.shape = model::PadShape::Circle;
    else if (shape == "oval") pad.shape = model::PadShape::Oval;
    else if (shape == "trapezoid") pad.shape = model::PadShape::Trapezoid;
    else if (shape == "roundrect") pad.shape = model::PadShape::RoundRect;
    else if (shape == "chamfered_rect") pad.shape = model::PadShape::ChamferedRect;
    else if (shape == "custom") pad.shape = model::PadShape::Custom;
    else pad.shape = model::PadShape::Rect;
    Point local{};
    if (NodeId a = d_.find(p, "at"); a != kNoNode) {
      local = xy(a);
      pad.angle = d_.number_at(a, 3).value_or(0.0);
    }
    pad.pos = fp.pos + geom::rotate(local, fp.angle);
    if (NodeId s = d_.find(p, "size"); s != kNoNode) {
      pad.size_x = d_.nm_at(s, 1).value_or(0);
      pad.size_y = d_.nm_at(s, 2).value_or(pad.size_x);
    }
    if (NodeId dr = d_.find(p, "drill"); dr != kNoNode) {
      std::size_t i = 1;
      if (d_.str_at(dr, 1) == "oval") {
        pad.drill_oval = true;
        i = 2;
      }
      pad.drill_x = d_.nm_at(dr, i).value_or(0);
      pad.drill_y = d_.nm_at(dr, i + 1).value_or(pad.drill_x);
      if (NodeId off = d_.find(dr, "offset"); off != kNoNode) pad.drill_offset = xy(off);
    }
    if (NodeId l = d_.find(p, "layers"); l != kNoNode) pad.copper = layers_mask(l, &pad.layers);
    // A plated through hole has copper on every copper layer, whatever the file lists (KiCad semantics;
    // verified on PCBench WordClock where P3 lists only F.Cu and KiCad's DRC checks it on B.Cu).
    if (pad.type == model::PadType::ThruHole) pad.copper = expand_copper("*.Cu");
    // A pad without a hole has copper on one side only: KiCad connects an SMD pad listed on "*.Cu" on its
    // footprint's side and reports a track reaching it on the other side as a missing connection (PCBench
    // Kefersender SMA_E1: pads 0 and 2, routed on B.Cu, stayed in KiCad's ratsnest).
    if ((pad.type == model::PadType::Smd || pad.type == model::PadType::Connect) && pad.drill_x == 0 && fi >= 0) {
      const model::LayerMask front = model::layer_bit(0), back = model::layer_bit(b_.copper_count() - 1);
      if ((pad.copper & front) && (pad.copper & back) && b_.copper_count() > 1) pad.copper = b_.footprints[static_cast<std::size_t>(fi)].back ? back : front;
    }
    if (NodeId r = d_.find(p, "roundrect_rratio"); r != kNoNode) pad.roundrect_ratio = d_.number_at(r, 1).value_or(0);
    if (NodeId r = d_.find(p, "chamfer_ratio"); r != kNoNode) pad.chamfer_ratio = d_.number_at(r, 1).value_or(0);
    if (NodeId c = d_.find(p, "chamfer"); c != kNoNode) {
      if (has_symbol(c, "top_left")) pad.chamfer_corners |= 1;
      if (has_symbol(c, "top_right")) pad.chamfer_corners |= 2;
      if (has_symbol(c, "bottom_left")) pad.chamfer_corners |= 4;
      if (has_symbol(c, "bottom_right")) pad.chamfer_corners |= 8;
    }
    if (NodeId r = d_.find(p, "rect_delta"); r != kNoNode) {
      pad.trapezoid_dx = d_.nm_at(r, 1).value_or(0);
      pad.trapezoid_dy = d_.nm_at(r, 2).value_or(0);
    }
    if (NodeId c = d_.find(p, "clearance"); c != kNoNode) pad.clearance = d_.nm_at(c, 1).value_or(-1);
    if (NodeId c = d_.find(p, "die_length"); c != kNoNode) pad.die_length = d_.nm_at(c, 1).value_or(0);
    // (die_delay) is in picoseconds, as a board unit before format 20250926 and as a time after: either way x 1e6 to attoseconds.
    if (NodeId c = d_.find(p, "die_delay"); c != kNoNode) pad.die_delay = d_.nm_at(c, 1).value_or(0);
    if (NodeId zc = d_.find(p, "zone_connect"); zc != kNoNode) pad.zone_connect = zone_connect(zc);
    if (pad.type == model::PadType::ThruHole) read_unconnected(p, true, pad.unconnected, pad.zone_layers);
    if (NodeId g = d_.find(p, "thermal_gap"); g != kNoNode) pad.thermal_gap = d_.nm_at(g, 1).value_or(-1);
    for (const char* key : {"thermal_bridge_width", "thermal_width"})  // KiCad 7+, KiCad 6
      if (NodeId w = d_.find(p, key); w != kNoNode) pad.thermal_bridge_width = d_.nm_at(w, 1).value_or(-1);
    if (NodeId a = d_.find(p, "thermal_bridge_angle"); a != kNoNode) pad.thermal_bridge_angle = d_.number_at(a, 1).value_or(-1);
    if (NodeId mm = d_.find(p, "solder_mask_margin"); mm != kNoNode) pad.mask_margin = d_.nm_at(mm, 1).value_or(INT64_MIN);
    if (NodeId prim = d_.find(p, "primitives"); prim != kNoNode) {
      auto stroke = [&](NodeId g) -> Coord {  // half the pen width, 0 when absent
        NodeId w = d_.find(g, "width");
        return w == kNoNode ? 0 : d_.nm_at(w, 1).value_or(0) / 2;
      };
      auto pt = [&](NodeId g, const char* key) { NodeId n = d_.find(g, key); return n == kNoNode ? Point{} : xy(n); };
      for (NodeId g : d_.children(prim)) {
        if (!d_.is_list(g)) continue;
        const std::string_view h = d_.head(g);
        model::Pad::CustomPrim cp;
        cp.radius = stroke(g);
        if (h == "gr_poly") {
          if (NodeId pts = d_.find(g, "pts"); pts != kNoNode) read_pts(pts, cp.pts, Point{}, 0);
        } else if (h == "gr_rect") {
          const Point a = pt(g, "start"), c = pt(g, "end");
          cp.pts = {a, {c.x, a.y}, c, {a.x, c.y}};
        } else if (h == "gr_line") {
          cp.kind = model::Pad::CustomPrim::Kind::Polyline;
          cp.pts = {pt(g, "start"), pt(g, "end")};
        } else if (h == "gr_circle") {
          cp.kind = model::Pad::CustomPrim::Kind::Disc;
          const Point c = pt(g, "center"), e = pt(g, "end");
          cp.pts = {c};
          cp.radius += static_cast<Coord>(std::llround(std::hypot(static_cast<double>(e.x - c.x), static_cast<double>(e.y - c.y))));
        } else if (h == "gr_arc") {
          cp.kind = model::Pad::CustomPrim::Kind::Polyline;
          if (d_.find(g, "mid") != kNoNode) {
            cp.pts = geom::arc_points(pt(g, "start"), pt(g, "mid"), pt(g, "end"), 5'000);
          } else if (NodeId an = d_.find(g, "angle"); an != kNoNode) {  // KiCad 5/6: start = centre, end = first point, angle in degrees
            const Point c = pt(g, "start"), e = pt(g, "end");
            const double a = d_.number_at(an, 1).value_or(0) * std::numbers::pi / 180.0;
            const double dx = static_cast<double>(e.x - c.x), dy = static_cast<double>(e.y - c.y);
            const int n = std::max(2, static_cast<int>(std::fabs(a) / 0.05) + 1);
            for (int i = 0; i <= n; ++i) {
              const double t = a * i / n, ct = std::cos(t), st = std::sin(t);
              cp.pts.push_back(c + Point{static_cast<Coord>(std::llround(dx * ct - dy * st)), static_cast<Coord>(std::llround(dx * st + dy * ct))});
            }
          }
        } else {
          continue;
        }
        if (!cp.pts.empty()) pad.custom_prims.push_back(std::move(cp));
      }
    }
    if (NodeId pf = d_.find(p, "pinfunction"); pf != kNoNode) pad.pinfunction = d_.str_at(pf, 1);
    if (NodeId pt = d_.find(p, "pintype"); pt != kNoNode) pad.pintype = d_.str_at(pt, 1);
    pad.net = read_net(p);
    fp.pads.push_back(static_cast<int>(b_.pads.size()));
    b_.pads.push_back(std::move(pad));
  }

  // Appends the points of a (pts (xy ..) (arc (start)(mid)(end)) ...) list, transformed by origin + rotation.
  void read_pts(NodeId pts, std::vector<Point>& out, Point origin, double angle) const {
    for (NodeId c : d_.children(pts)) {
      if (!d_.is_list(c)) continue;
      const std::string_view h = d_.head(c);
      if (h == "xy") {
        out.push_back(origin + geom::rotate(xy(c), angle));
      } else if (h == "arc") {
        // Outline arcs (zone fills around round pads, rounded board corners): flatten with 0.1 µm chords so
        // clearances measured to the outline stay exact within KiCad's DRC epsilon.
        const NodeId s = d_.find(c, "start"), m = d_.find(c, "mid"), e = d_.find(c, "end");
        if (s == kNoNode || m == kNoNode || e == kNoNode) continue;
        const auto arc = geom::arc_points(origin + geom::rotate(xy(s), angle), origin + geom::rotate(xy(m), angle),
                                          origin + geom::rotate(xy(e), angle), 100);
        out.insert(out.end(), arc.begin(), arc.end());
      }
    }
  }

  void read_graphic(NodeId g, int fi, Point origin, double angle, bool local) {
    model::Graphic gr;
    gr.node = g;
    gr.footprint = fi;
    if (NodeId l = d_.find(g, "layer"); l != kNoNode) gr.layer = d_.str_at(l, 1);
    // Keep only layers that matter for routing, placement, and board-level user-layer route guides.
    const bool user_layer = fi < 0 && (gr.layer.starts_with("User.") || gr.layer == "Dwgs.User" ||
                                       gr.layer == "Cmts.User" || gr.layer == "Eco1.User" || gr.layer == "Eco2.User");
    const bool keep = gr.layer == "Edge.Cuts" || b_.copper_index(gr.layer) >= 0 || gr.layer.ends_with(".CrtYd") ||
                      gr.layer == "Margin" || gr.layer == "F.Mask" || gr.layer == "B.Mask" || user_layer;
    if (!keep) return;
    const std::string_view h = d_.head(g);
    const std::string_view kind = h.substr(3);  // after "gr_" / "fp_"
    auto tf = [&](Point p) { return local ? origin + geom::rotate(p, angle) : p; };
    if (NodeId s = d_.find(g, "stroke"); s != kNoNode) gr.width = child_nm(s, "width");
    else gr.width = child_nm(g, "width");
    if (NodeId fl = d_.find(g, "fill"); fl != kNoNode) {
      const std::string v = d_.str_at(fl, 1);
      gr.filled = v == "solid" || v == "yes";
    } else {
      // KiCad <= 6 wrote no fill token: polygons were always filled, other shapes never.
      const std::string_view k2 = d_.head(g).substr(3);
      gr.filled = k2 == "poly";
    }
    if (kind == "line") {
      gr.kind = model::Graphic::Kind::Line;
      gr.a = tf(child_xy(g, "start"));
      gr.b = tf(child_xy(g, "end"));
    } else if (kind == "arc") {
      gr.kind = model::Graphic::Kind::Arc;
      if (d_.find(g, "mid") != kNoNode) {
        gr.a = tf(child_xy(g, "start"));
        gr.c = tf(child_xy(g, "mid"));
        gr.b = tf(child_xy(g, "end"));
      } else {
        // KiCad <= 5: (start CENTRE) (end START-POINT) (angle SWEEP), sweep clockwise on screen.
        const Point centre = child_xy(g, "start"), p0 = child_xy(g, "end");
        double sweep = 0;
        if (NodeId an = d_.find(g, "angle"); an != kNoNode) sweep = d_.number_at(an, 1).value_or(0.0);
        const Point rel = p0 - centre;
        if (sweep == 0.0) {
          // KiCad reads a legacy arc with angle 0 as a full circle (`kicad-cli pcb upgrade` writes start = end and
          // the opposite point as mid). On Edge.Cuts that is a round cut-out (PCBench kitspace_d20_tri_r1.0).
          gr.kind = model::Graphic::Kind::Circle;
          gr.a = tf(centre);
          gr.b = tf(p0);
        } else {
          gr.a = tf(p0);
          gr.c = tf(centre + geom::rotate(rel, -sweep / 2));
          gr.b = tf(centre + geom::rotate(rel, -sweep));
        }
      }
    } else if (kind == "circle") {
      gr.kind = model::Graphic::Kind::Circle;
      gr.a = tf(child_xy(g, "center"));
      gr.b = tf(child_xy(g, "end"));
    } else if (kind == "rect") {
      gr.kind = model::Graphic::Kind::Rect;
      // A rotated footprint turns the rectangle into a polygon; store all four corners.
      const Point s = child_xy(g, "start"), e = child_xy(g, "end");
      gr.a = tf(s);
      gr.b = tf(e);
      gr.pts = {tf(s), tf(Point{e.x, s.y}), tf(e), tf(Point{s.x, e.y})};
    } else if (kind == "poly") {
      gr.kind = model::Graphic::Kind::Poly;
      if (NodeId pts = d_.find(g, "pts"); pts != kNoNode) read_pts(pts, gr.pts, local ? origin : Point{}, local ? angle : 0);
    } else if (kind == "curve") {
      gr.kind = model::Graphic::Kind::Curve;
      if (NodeId pts = d_.find(g, "pts"); pts != kNoNode) read_pts(pts, gr.pts, local ? origin : Point{}, local ? angle : 0);
    } else {
      return;
    }
    gr.net = read_net(g);
    if (fi >= 0) b_.footprints[static_cast<std::size_t>(fi)].graphics.push_back(static_cast<int>(b_.graphics.size()));
    b_.graphics.push_back(std::move(gr));
  }

  void read_text(NodeId t, int fi, Point origin, double angle) {
    model::Text tx;
    tx.footprint = fi;
    if (NodeId l = d_.find(t, "layer"); l != kNoNode) tx.layer = d_.str_at(l, 1);
    // Copper text is an obstacle; mask text opens the mask; board-level user-layer text carries route-guide labels.
    const bool user_layer = fi < 0 && (tx.layer.starts_with("User.") || tx.layer == "Dwgs.User" ||
                                       tx.layer == "Cmts.User" || tx.layer == "Eco1.User" || tx.layer == "Eco2.User");
    if (b_.copper_index(tx.layer) < 0 && tx.layer != "F.Mask" && tx.layer != "B.Mask" && !user_layer) return;
    const bool fp_text = d_.head(t) == "fp_text";
    tx.text = d_.str_at(t, fp_text ? 2 : 1);
    Point p{};
    if (NodeId a = d_.find(t, "at"); a != kNoNode) {
      p = xy(a);
      tx.angle = d_.number_at(a, 3).value_or(0.0);  // absolute in KiCad files
    }
    tx.pos = fi >= 0 ? origin + geom::rotate(p, angle) : p;
    tx.hidden = yes(t, "hide");
    if (NodeId e = d_.find(t, "effects"); e != kNoNode) {
      if (NodeId f = d_.find(e, "font"); f != kNoNode) {
        if (NodeId s = d_.find(f, "size"); s != kNoNode) {
          tx.height = d_.nm_at(s, 1).value_or(0);
          tx.width = d_.nm_at(s, 2).value_or(tx.height);
        }
        tx.thickness = child_nm(f, "thickness");
      }
      if (NodeId j = d_.find(e, "justify"); j != kNoNode) {
        if (has_symbol(j, "left")) tx.justify_h = -1;
        if (has_symbol(j, "right")) tx.justify_h = 1;
        if (has_symbol(j, "top")) tx.justify_v = -1;
        if (has_symbol(j, "bottom")) tx.justify_v = 1;
        tx.mirror = has_symbol(j, "mirror");
      }
      if (yes(e, "hide")) tx.hidden = true;
    }
    b_.texts.push_back(std::move(tx));
  }

  void read_segment(NodeId s) {
    model::Track t;
    t.node = s;
    t.a = child_xy(s, "start");
    t.b = child_xy(s, "end");
    t.width = child_nm(s, "width");
    if (NodeId l = d_.find(s, "layer"); l != kNoNode) t.layer = b_.copper_index(d_.str_at(l, 1));
    t.net = read_net(s);
    t.locked = yes(s, "locked");
    b_.tracks.push_back(t);
  }

  void read_arc(NodeId s) {
    model::ArcTrack t;
    t.node = s;
    t.a = child_xy(s, "start");
    t.mid = child_xy(s, "mid");
    t.b = child_xy(s, "end");
    t.width = child_nm(s, "width");
    if (NodeId l = d_.find(s, "layer"); l != kNoNode) t.layer = b_.copper_index(d_.str_at(l, 1));
    t.net = read_net(s);
    t.locked = yes(s, "locked");
    b_.arcs.push_back(t);
  }

  // Tracks and arcs that are members of a tuning pattern, which the diff-pair coupling test leaves out (KiCad 10.0.6
  // drc_test_provider_diff_pair_coupling.cpp, isInTuningPattern: the item's parent group is a tuning_pattern generator).
  void mark_tuning_patterns(NodeId root) {
    std::set<std::string> members;
    for (NodeId c : d_.children(root)) {
      if (!d_.is_list(c) || d_.head(c) != "generated") continue;
      const NodeId type = d_.find(c, "type");
      if (type == kNoNode || d_.str_at(type, 1) != "tuning_pattern") continue;
      if (const NodeId m = d_.find(c, "members"); m != kNoNode)
        for (std::size_t i = 1; i < d_.children(m).size(); ++i) members.insert(d_.str_at(m, i));
    }
    if (members.empty()) return;
    auto in = [&](NodeId n) {
      const NodeId u = d_.find(n, "uuid");
      return u != kNoNode && members.contains(d_.str_at(u, 1));
    };
    for (auto& t : b_.tracks) t.tuning_pattern = in(t.node);
    for (auto& t : b_.arcs) t.tuning_pattern = in(t.node);
  }

  // The unconnected-layer mode of a via or pad, token by token in file order as PCB_IO_KICAD_SEXPR_PARSER sets it: a via's
  // (remove_unused_layers) and (keep_end_layers) only switch removal on, a pad's set it either way; (start_end_only) is a via's.
  void read_unconnected(NodeId n, bool pad, model::UnconnectedLayers& mode, model::LayerMask& zone_layers) const {
    using U = model::UnconnectedLayers;
    auto value = [&](NodeId c) {
      const std::string v = d_.str_at(c, 1);
      return v.empty() || v == "yes" || v == "true";
    };
    for (NodeId c : d_.children(n)) {
      const bool list = d_.is_list(c);
      const std::string_view h = list ? d_.head(c) : d_.raw(c);
      const bool on = !list || value(c);
      if (h == "remove_unused_layers") {
        if (pad) mode = on ? U::RemoveAll : U::KeepAll;
        else if (on) mode = U::RemoveAll;
      } else if (h == "keep_end_layers") {
        if (pad) mode = on ? U::RemoveExceptStartEnd : U::RemoveAll;
        else if (on) mode = U::RemoveExceptStartEnd;
      } else if (h == "start_end_only" && !pad) {
        if (on) mode = U::StartEndOnly;
      } else if (h == "zone_layer_connections" && list) {
        zone_layers = 0;
        for (std::size_t i = 1; i < d_.children(c).size(); ++i)
          if (const int l = b_.copper_index(d_.str_at(c, i)); l >= 0) zone_layers |= model::layer_bit(l);
      }
    }
  }

  void read_via(NodeId v) {
    model::Via via;
    via.node = v;
    if (has_symbol(v, "blind")) via.type = model::ViaType::Blind;
    else if (has_symbol(v, "micro")) via.type = model::ViaType::Micro;
    if (NodeId t = d_.find(v, "type"); t != kNoNode) {  // possible newer syntax
      const std::string s = d_.str_at(t, 1);
      if (s == "blind" || s == "buried") via.type = model::ViaType::Blind;
      if (s == "micro") via.type = model::ViaType::Micro;
    }
    via.pos = child_xy(v, "at");
    via.size = child_nm(v, "size");
    via.drill = child_nm(v, "drill");
    via.layer_top = 0;
    via.layer_bottom = b_.copper_count() - 1;
    if (NodeId l = d_.find(v, "layers"); l != kNoNode) {
      const int a = b_.copper_index(d_.str_at(l, 1)), c = b_.copper_index(d_.str_at(l, 2));
      if (a >= 0 && c >= 0) {
        via.layer_top = std::min(a, c);
        via.layer_bottom = std::max(a, c);
      }
    }
    via.net = read_net(v);
    via.locked = yes(v, "locked");
    via.free = yes(v, "free");
    read_unconnected(v, false, via.unconnected, via.zone_layers);
    b_.vias.push_back(via);
  }

  void read_zone(NodeId z, int fi) {
    model::Zone zone;
    zone.node = z;
    zone.footprint = fi;
    zone.net = read_net(z);
    if (zone.net == 0)
      if (NodeId nn = d_.find(z, "net_name"); nn != kNoNode) {
        const std::string s = d_.str_at(nn, 1);
        if (!s.empty()) zone.net = intern_net(s);
      }
    if (NodeId l = d_.find(z, "layer"); l != kNoNode) zone.copper |= layers_mask(l, &zone.layers);
    if (NodeId l = d_.find(z, "layers"); l != kNoNode) zone.copper |= layers_mask(l, &zone.layers);
    if (NodeId n = d_.find(z, "name"); n != kNoNode) zone.name = d_.str_at(n, 1);
    if (NodeId u = d_.find(z, "uuid"); u != kNoNode) zone.uuid = d_.str_at(u, 1);
    if (NodeId p = d_.find(z, "priority"); p != kNoNode) zone.priority = static_cast<int>(d_.number_at(p, 1).value_or(0));
    if (NodeId cp = d_.find(z, "connect_pads"); cp != kNoNode) {
      if (NodeId c = d_.find(cp, "clearance"); c != kNoNode) zone.clearance = d_.nm_at(c, 1).value_or(-1);
      const std::string mode = d_.str_at(cp, 1);
      if (mode == "yes") zone.connect = model::ZoneConnect::Full;
      else if (mode == "no") zone.connect = model::ZoneConnect::None;
      else if (mode == "thru_hole_only") zone.connect = model::ZoneConnect::ThtThermal;
    }
    if (NodeId mt = d_.find(z, "min_thickness"); mt != kNoNode) zone.min_thickness = d_.nm_at(mt, 1).value_or(zone.min_thickness);
    if (NodeId fl = d_.find(z, "fill"); fl != kNoNode) {
      if (NodeId g = d_.find(fl, "thermal_gap"); g != kNoNode) zone.thermal_gap = d_.nm_at(g, 1).value_or(zone.thermal_gap);
      if (NodeId w = d_.find(fl, "thermal_bridge_width"); w != kNoNode)
        zone.thermal_bridge_width = d_.nm_at(w, 1).value_or(zone.thermal_bridge_width);
      if (NodeId m = d_.find(fl, "island_removal_mode"); m != kNoNode) zone.island_removal = static_cast<int>(d_.number_at(m, 1).value_or(0));
      // Written as the area in mm² (ZONE::GetMinIslandArea / IU_PER_MM, formatted as a length).
      if (NodeId a = d_.find(fl, "island_area_min"); a != kNoNode) zone.island_area_min = d_.number_at(a, 1).value_or(0) * 1e12;
      if (NodeId m = d_.find(fl, "mode"); m != kNoNode) zone.hatched = d_.str_at(m, 1) == "hatch";
    }
    if (NodeId at = d_.find(z, "attr"); at != kNoNode) zone.teardrop = d_.find(at, "teardrop") != kNoNode;
    if (NodeId k = d_.find(z, "keepout"); k != kNoNode) {
      zone.rule_area = true;
      auto na = [&](std::string_view what) {
        const NodeId c = d_.find(k, what);
        return c != kNoNode && d_.str_at(c, 1) == "not_allowed";
      };
      zone.keepout_tracks = na("tracks");
      zone.keepout_vias = na("vias");
      zone.keepout_pads = na("pads");
      zone.keepout_pour = na("copperpour");
      zone.keepout_footprints = na("footprints");
    }
    for (NodeId poly : d_.find_all(z, "polygon")) {
      std::vector<Point> pts;
      if (NodeId p = d_.find(poly, "pts"); p != kNoNode) read_pts(p, pts, Point{}, 0);
      zone.outline.push_back(std::move(pts));
    }
    for (NodeId fill : d_.find_all(z, "filled_polygon")) {
      int li = -1;
      if (NodeId l = d_.find(fill, "layer"); l != kNoNode) li = b_.copper_index(d_.str_at(l, 1));
      // KiCad 5 omits the fill layer; only a single copper layer makes it unambiguous.
      else if (std::popcount(zone.copper) == 1) li = std::countr_zero(zone.copper);
      std::vector<Point> pts;
      if (NodeId p = d_.find(fill, "pts"); p != kNoNode) read_pts(p, pts, Point{}, 0);
      zone.fills.emplace_back(li, std::move(pts));
    }
    b_.zones.push_back(std::move(zone));
  }

  const Document& d_;
  Board b_;
  std::unordered_map<int, NetId> by_number_;
};

}  // namespace

model::Board read_board(const sexpr::Document& doc) {
  // Edits are text replacements applied by write(); the parsed tree still holds the original text. Reading an
  // edited document must give the edited board, so parse the written text (found by the placer: reading an
  // edited tree returned the board before the edits).
  if (doc.modified()) {
    const sexpr::Document fresh = sexpr::Document::parse(doc.write());
    return Reader(fresh).run();
  }
  return Reader(doc).run();
}

LoadedBoard read_board_file(const std::string& path) {
  LoadedBoard lb{sexpr::Document::load(path), {}};
  lb.board = read_board(lb.doc);
  return lb;
}

}  // namespace tmk::io
