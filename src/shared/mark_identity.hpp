#pragma once
// Display identity by panel marks (claudedocs/panel-mark-identification.md).
// Every cockpit panel page paints a block per gauge naming its panel and
// gauge (panel_marks.hpp); the bridge reads each panel texture once and keeps
// here what it found.
//
// A display is named by a key built from its gauge, the one stable name: the
// panel names a page reports ("VCockpit02") are MSFS's running numbers over
// every attachment's panels in load order, and change between loads (the
// Fenix A320's FAP EFB loaded first once and moved every cockpit panel up by
// one, 2026-11-04). "@PFD_Captain" is the texture carrying that gauge; where
// several textures carry the same gauge (the A350's two EFIS panels),
// "@EFIS#1/2" is the second of the two, in panel number order, which a shift
// of the whole list keeps. Until all twins have been seen together, such a
// key only resolves while exactly that many textures carry the gauge; once
// every twin's VCockpit panel order has been recorded, a surviving twin
// stays resolved to its remembered panel during a partial replacement, and
// the remembered order is pruned on a session or profile change once no
// texture carries the gauge.
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>
#include "display_sides.hpp"
#include "panel_marks.hpp"

namespace taxi_camera::mark_identity {
inline constexpr std::size_t KeySize = 32;
using Key = std::array<char, KeySize>;

// "@gauge", or "@gauge#rank/count" for one of count textures carrying the
// gauge; the gauge name is cut to fit.
inline Key make_key(const char* gauge, unsigned rank = 0, unsigned count = 1) noexcept {
  Key key{};
  char suffix[16]{};
  if (count > 1)
    std::snprintf(suffix, sizeof(suffix), "#%u/%u", rank, count);
  const std::size_t room = key.size() - 2 - std::strlen(suffix);
  std::size_t at = 0;
  key[at++] = '@';
  for (std::size_t i = 0; gauge && gauge[i] && i < room; ++i)
    key[at++] = gauge[i];
  for (std::size_t i = 0; suffix[i]; ++i)
    key[at++] = suffix[i];
  return key;
}
// A display key; anything else (a panel.cfg texture= name, or a
// "VCockpitNN/gauge" key from a test build) has to be converted first.
inline bool is_key(const char* name) noexcept {
  return name && name[0] == '@' && name[1];
}
struct ParsedKey {
  std::string gauge;
  unsigned rank = 0, count = 1;
};
inline bool parse_key(const char* key, ParsedKey& out) {
  if (!is_key(key))
    return false;
  out = {};
  std::string text(key + 1);
  if (const auto hash = text.rfind('#'); hash != std::string::npos) {
    unsigned rank = 0, count = 0;
    char extra = 0;
    if (std::sscanf(text.c_str() + hash, "#%u/%u%c", &rank, &count, &extra) == 2 && count > 1 && rank < count) {
      out.rank = rank;
      out.count = count;
      text.resize(hash);
    }
  }
  out.gauge = text;
  return !out.gauge.empty();
}
// The number in a panel name ("VCockpit02" is 2), for ordering.
inline unsigned panel_number(const char* section) noexcept {
  while (section && *section && (*section < '0' || *section > '9'))
    ++section;
  return section ? static_cast<unsigned>(std::strtoul(section, nullptr, 10)) : 0;
}
// Whether Taxi Cam's display package is not loaded: no panel texture has
// carried a mark, MissingMarkPictures pictures came back without one, and
// they were of a cockpit, MissingMarkTextures panel textures listed at the
// same time each pictured without a mark. A cockpit draws many panel pages
// at once (the Fenix A320 in a flight: 20 listed, 14 read, 2026-11-05). The
// MSFS 2024 main menu shows the aircraft without its cockpit pages: it drew
// one display-shaped texture at a time, recreating it, and its 10 pictures
// without marks gave the verdict while the package was loaded (2026-11-05).
// empty_textures is the most textures listed at once with such a picture.
//
// The first pictures of a load can carry no marks: a page paints them by
// itself when it loads, but may not have painted yet, or its own window may
// have ended before the bridge's request. Loading the iniBuilds A350 gave 8
// pictures without marks of 3 textures within 1.0 s of the request and its
// first mark 0.45 s later (2026-11-05). The verdict therefore also waits for the scan to
// settle (scan_settled): textures listed, each read or tried MarkTries
// times (300 ms for the first two retries after a show, then 1 s apart), or
// 10 s since the marks were last asked for.
// Once given, it holds until a texture is read or the aircraft session
// changes (reset), so a texture created later does not take it back.
inline constexpr unsigned MissingMarkPictures = 8, MissingMarkTextures = 3;
inline bool package_inactive(bool any_read, unsigned empty_pictures, unsigned empty_textures) noexcept {
  return !any_read && empty_pictures >= MissingMarkPictures && empty_textures >= MissingMarkTextures;
}
class PackageVerdict {
 public:
  bool observe(bool any_read, unsigned empty_pictures, unsigned empty_textures, bool scan_settled) noexcept {
    if (any_read)
      inactive_ = false;
    else if (scan_settled && package_inactive(any_read, empty_pictures, empty_textures))
      inactive_ = true;
    return inactive_;
  }
  void reset() noexcept { inactive_ = false; }
  bool inactive() const noexcept { return inactive_; }

 private:
  bool inactive_ = false;
};

// First retry delays after asking cockpit pages to re-show their marks:
// taxi-cam-marks.js polls every 250 ms (IDLE_POLL_MS), so probe soon after
// a show instead of waiting a full second (issue #200).
inline constexpr std::uint64_t MarkAskRetryMs = 300, MarkRetryMs = 1000;
inline constexpr std::uint64_t mark_retry_delay_ms(unsigned tries, bool after_show) noexcept {
  return after_show && tries < 2 ? MarkAskRetryMs : MarkRetryMs;
}

// A panel texture whose marks were read can be destroyed at any time: the
// simulator and its aircraft recreate them in flight (the Fenix A320: 59
// times in 86 minutes, 2026-11-08), and the page behind the new texture took
// its marks down long ago. So the marks go up whenever a read texture goes,
// and stay up HoldMs past the last one, the time its replacement takes to be
// listed and read. A loss while the marks are up for its panel needs no show
// of its own, and shows from marks down are at least GapMs apart however fast
// textures go; the caller asks at once for a loss on a panel the marks are
// not up for (ReplacementTargets), by passing no last show.
class ReplacementWatch {
 public:
  static constexpr std::uint64_t HoldMs = 5000, GapMs = 10000;
  void lost(std::uint64_t now, bool marks_up) noexcept {
    owed_ = owed_ || !marks_up;
    hold_until_ = now + HoldMs;
  }
  bool due(std::uint64_t now, bool marks_up, std::uint64_t last_show_ms) const noexcept {
    return owed_ && !marks_up && (!last_show_ms || now >= last_show_ms + GapMs);
  }
  // The marks went up. Only a show that serves a loss holds them up.
  void shown(std::uint64_t now) noexcept {
    if (owed_)
      hold_until_ = std::max(hold_until_, now + HoldMs);
    owed_ = false;
  }
  // The marks came down. Inside the hold (the time limit, in a long burst of
  // losses) the latest replacements still need them: another show is owed.
  void taken_down(std::uint64_t now) noexcept { owed_ = owed_ || now < hold_until_; }
  // Whether the marks must stay up, or go up, for a replacement.
  bool pending(std::uint64_t now) const noexcept { return owed_ || now < hold_until_; }
  void reset() noexcept { *this = {}; }

 private:
  bool owed_ = false;
  std::uint64_t hold_until_ = 0;
};

// Per-side hold for a previously routed display texture that was just
// destroyed: avoids flashing the missing-displays message while another
// display stays live and the replacement is still being read. Unrelated
// texture losses never arm a side, and an unfound side stays unheld. When a
// show has to wait out ReplacementWatch::GapMs, the hold stays active until
// shown(now) extends it by HoldMs, capped at GapMs + HoldMs from arming.
class LostDisplayHold {
 public:
  void lost_side(unsigned side, std::uint64_t now, bool marks_up = false) noexcept {
    if (side >= until_.size())
      return;
    if (!active(side, now))
      armed_at_[side] = now;
    until_[side] = now + ReplacementWatch::HoldMs;
    owed_[side] = !marks_up;
  }
  void shown(std::uint64_t now) noexcept {
    for (unsigned side = 0; side < until_.size(); ++side) {
      if (!owed_[side])
        continue;
      owed_[side] = false;
      const auto cap = armed_at_[side] + ReplacementWatch::GapMs + ReplacementWatch::HoldMs;
      until_[side] = std::min(cap, std::max(until_[side], now + ReplacementWatch::HoldMs));
    }
  }
  void routed(unsigned side) noexcept {
    if (side >= until_.size())
      return;
    armed_at_[side] = 0;
    until_[side] = 0;
    owed_[side] = false;
  }
  bool active(unsigned side, std::uint64_t now) const noexcept {
    if (side >= until_.size() || !until_[side])
      return false;
    if (now >= armed_at_[side] + ReplacementWatch::GapMs + ReplacementWatch::HoldMs)
      return false;
    return owed_[side] || now < until_[side];
  }
  void reset() noexcept {
    armed_at_ = {};
    until_ = {};
    owed_ = {};
  }

 private:
  std::array<std::uint64_t, MaxDisplaySides> armed_at_{}, until_{};
  std::array<bool, MaxDisplaySides> owed_{};
};

// The pages a replacement's show is for: the panels of the read textures
// lost since the marks last came down with no replacement waiting. Other
// pages stay dark, so a panel Taxi Cam never reads shows no mark in flight.
class ReplacementTargets {
 public:
  // panel: the lost texture's panel number, 0 when unknown.
  void lost(unsigned panel) noexcept {
    const auto bit = panel_marks::panel_bit(panel);
    mask_ |= bit;
    all_ = all_ || !bit;
  }
  // The mask to show, 0 for every page.
  std::uint64_t mask() const noexcept { return all_ ? 0 : mask_; }
  // Whether a show of that mask (0: every page) has these panels' marks up.
  bool covered_by(std::uint64_t shown) const noexcept { return !shown || (!all_ && !(mask_ & ~shown)); }
  void reset() noexcept { *this = {}; }

 private:
  std::uint64_t mask_ = 0;
  bool all_ = false;
};

struct Gauge {
  std::array<char, 48> section{}, name{};
  std::uint8_t index{};
  // Gauge rectangle and panel size in page pixels.
  std::uint16_t x{}, y{}, width{}, height{}, panel_width{}, panel_height{};
  // The gauge rectangle in a texture of this size (texture_rect).
  bool rect_in(unsigned texture_width, unsigned texture_height, panel_marks::Rect& out) const noexcept {
    panel_marks::Mark m;
    m.x = x, m.y = y, m.width = width, m.height = height, m.panel_width = panel_width, m.panel_height = panel_height;
    return panel_marks::texture_rect(m, texture_width, texture_height, out);
  }
};
struct Texture {
  std::uint64_t id{};
  bool copied{};  // Marks inherited from the texture the simulator copied into this one.
  std::vector<Gauge> gauges;
  // Its identifying gauge: the first one read.
  const Gauge* first() const noexcept {
    return gauges.empty()
               ? nullptr
               : &*std::min_element(gauges.begin(), gauges.end(), [](const Gauge& a, const Gauge& b) { return a.index < b.index; });
  }
  // The gauge of that name; a name cut short to fit a key (prefix) matches
  // the gauge it was cut from.
  const Gauge* gauge(const std::string& name, bool prefix = false) const noexcept {
    for (const auto& g : gauges)
      if (prefix ? std::strncmp(g.name.data(), name.c_str(), name.size()) == 0 : name == g.name.data())
        return &g;
    return nullptr;
  }
};

class Store {
 public:
  void clear() noexcept {
    textures_.clear();
    known_twins_.clear();
  }
  void prune_twins() noexcept {
    known_twins_.erase(std::remove_if(known_twins_.begin(), known_twins_.end(),
                                      [&](const TwinPanels& entry) { return owners(entry.gauge, entry.prefix).empty(); }),
                       known_twins_.end());
  }
  const std::vector<Texture>& textures() const noexcept { return textures_; }
  const Texture* find(std::uint64_t id) const noexcept {
    for (const auto& texture : textures_)
      if (texture.id == id)
        return &texture;
    return nullptr;
  }
  // A picture's marks: gauge blocks only. Returns true when they are new.
  bool read(std::uint64_t id, const panel_marks::Mark* marks, std::size_t count) {
    Texture texture{id, false, {}};
    for (std::size_t i = 0; i < count; ++i) {
      if (marks[i].kind != panel_marks::Kind::gauge)
        continue;
      Gauge gauge;
      gauge.section = marks[i].name;
      gauge.name = marks[i].gauge_name;
      gauge.index = marks[i].gauge;
      gauge.x = marks[i].x, gauge.y = marks[i].y, gauge.width = marks[i].width, gauge.height = marks[i].height;
      gauge.panel_width = marks[i].panel_width, gauge.panel_height = marks[i].panel_height;
      texture.gauges.push_back(gauge);
    }
    if (texture.gauges.empty())
      return false;
    std::sort(texture.gauges.begin(), texture.gauges.end(), [](const Gauge& a, const Gauge& b) { return a.index < b.index; });
    for (auto& existing : textures_)
      if (existing.id == id) {
        const bool changed = existing.copied || existing.gauges.size() != texture.gauges.size() ||
                             !std::equal(existing.gauges.begin(), existing.gauges.end(), texture.gauges.begin(), same);
        existing = std::move(texture);
        return changed;
      }
    textures_.push_back(std::move(texture));
    return true;
  }
  // Forget textures that are gone.
  template <class Alive>
  void retain(Alive alive) {
    std::erase_if(textures_, [&](const Texture& texture) { return !alive(texture.id); });
  }
  // The simulator copies some displays into another texture and shows that
  // one (FlyByWire A380X, FSLabs): the copy carries the same picture, so it
  // takes the source's marks. feeds are (source, destination) copies.
  // Returns how many textures took marks.
  template <class Alive>
  std::size_t inherit(const std::pair<std::uint64_t, std::uint64_t>* feeds, std::size_t count, Alive alive) {
    std::size_t taken = 0;
    for (bool more = true; more;) {
      more = false;
      for (std::size_t i = 0; i < count; ++i) {
        const auto [from, to] = feeds[i];
        const auto* source = find(from);
        if (!source || find(to) || !alive(to))
          continue;
        Texture copy{to, true, source->gauges};
        textures_.push_back(std::move(copy));
        more = true;
        ++taken;
      }
    }
    return taken;
  }
  // The textures carrying a gauge, one per panel (a recreated panel's newest
  // texture; copies follow their source), in panel number order.
  std::vector<const Texture*> owners(const std::string& gauge, bool prefix = false) const {
    std::vector<const Texture*> out;
    for (const auto& texture : textures_) {
      const auto* g = texture.copied ? nullptr : texture.gauge(gauge, prefix);
      if (!g)
        continue;
      const auto panel = panel_number(g->section.data());
      auto same_panel = std::find_if(out.begin(), out.end(),
                                     [&](const Texture* t) { return panel_number(t->gauge(gauge, prefix)->section.data()) == panel; });
      if (same_panel == out.end())
        out.push_back(&texture);
      else if (texture.id > (*same_panel)->id)
        *same_panel = &texture;
    }
    std::sort(out.begin(), out.end(), [&](const Texture* a, const Texture* b) {
      return panel_number(a->gauge(gauge, prefix)->section.data()) < panel_number(b->gauge(gauge, prefix)->section.data());
    });
    return out;
  }
  // A texture's key: its identifying gauge, ranked among the textures that
  // carry it. A copy has its source's. None when its own panel is not among
  // them (a copy whose source is gone): any key would name another texture.
  Key key_of(const Texture& texture) const {
    const auto* first = texture.first();
    if (!first)
      return {};
    const std::string gauge = first->name.data();
    const auto list = owners(gauge);
    const auto panel = panel_number(first->section.data());
    for (std::size_t i = 0; i < list.size(); ++i)
      if (panel_number(list[i]->gauge(gauge)->section.data()) == panel)
        return make_key(gauge.c_str(), static_cast<unsigned>(i), static_cast<unsigned>(list.size()));
    return {};
  }
  // The live texture showing the display named by key: the gauge's texture
  // (the ranked one when all twins are present, or a surviving twin's
  // remembered VCockpit panel once the full twin order has been seen), then
  // along the simulator's copies to the texture it shows.
  std::uint64_t resolve(const char* key, const std::pair<std::uint64_t, std::uint64_t>* feeds, std::size_t count) const {
    ParsedKey parsed;
    if (!parse_key(key, parsed))
      return 0;
    // A key as long as a key can be was cut to fit: its gauge name is a prefix.
    const bool prefix = std::strlen(key) == KeySize - 1;
    const auto list = owners(parsed.gauge, prefix);
    std::uint64_t id = 0;
    if (list.size() == parsed.count) {
      id = list[parsed.rank]->id;
      if (parsed.count > 1)
        remember_twins(parsed.gauge, prefix, parsed.count, list);
    } else if (parsed.count > 1 && !list.empty() && list.size() < parsed.count) {
      // Once every twin's VCockpit panel order is established, a temporary
      // single-panel replacement keeps the surviving twin bound to its panel.
      if (const unsigned panel = remembered_twin_panel(parsed.gauge, prefix, parsed.count, parsed.rank))
        for (const auto* owner : list)
          if (panel_number(owner->gauge(parsed.gauge, prefix)->section.data()) == panel) {
            id = owner->id;
            break;
          }
    }
    if (!id)
      return 0;
    // Only into a copy that carries the gauge (one with marks of its own is
    // another display), and the newest such copy.
    for (std::size_t step = 0; step < count; ++step) {
      std::uint64_t next = 0;
      for (std::size_t i = 0; i < count; ++i) {
        const auto* to = feeds[i].first == id ? find(feeds[i].second) : nullptr;
        if (to && to->copied && to->gauge(parsed.gauge, prefix) && to->id > next)
          next = to->id;
      }
      if (!next)
        break;
      id = next;
    }
    return id;
  }

 private:
  struct TwinPanels {
    std::string gauge;
    bool prefix = false;
    std::uint8_t count = 0;
    std::vector<unsigned> panels;
  };
  void remember_twins(const std::string& gauge, bool prefix, std::uint8_t count, const std::vector<const Texture*>& list) const {
    std::vector<unsigned> panels;
    panels.reserve(list.size());
    for (const auto* owner : list) {
      const unsigned panel = panel_number(owner->gauge(gauge, prefix)->section.data());
      if (!panel)
        return;
      panels.push_back(panel);
    }
    for (auto& entry : known_twins_)
      if (entry.gauge == gauge && entry.prefix == prefix && entry.count == count) {
        entry.panels = std::move(panels);
        return;
      }
    known_twins_.push_back({gauge, prefix, count, std::move(panels)});
  }
  unsigned remembered_twin_panel(const std::string& gauge, bool prefix, std::uint8_t count, std::uint8_t rank) const noexcept {
    for (const auto& entry : known_twins_)
      if (entry.gauge == gauge && entry.prefix == prefix && entry.count == count && rank < entry.panels.size())
        return entry.panels[rank];
    return 0;
  }
  static bool same(const Gauge& a, const Gauge& b) noexcept {
    return a.section == b.section && a.name == b.name && a.index == b.index && a.x == b.x && a.y == b.y && a.width == b.width &&
           a.height == b.height && a.panel_width == b.panel_width && a.panel_height == b.panel_height;
  }
  std::vector<Texture> textures_;
  mutable std::vector<TwinPanels> known_twins_;
};
}  // namespace taxi_camera::mark_identity
