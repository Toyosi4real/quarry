// A made-up product catalogue, so the console has something to search before
// any real data is loaded. Every product is derived from its number alone,
// so the catalogue is the same on every run.
#pragma once
#include <cstdio>
#include <random>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace quarry::demo {

using json = nlohmann::json;

struct Category {
  const char* name;
  double lo, hi;
  std::vector<const char*> nouns, features, uses;
};

inline const std::vector<Category>& categories() {
  static const std::vector<Category> c = {
    {"headphones", 29, 549,
     {"wireless headphones", "noise cancelling headphones", "studio monitor headphones", "open-back headphones", "true wireless earbuds", "gaming headset"},
     {"active noise cancellation", "40 hour battery life", "multipoint Bluetooth pairing", "memory foam ear cushions", "a detachable boom microphone", "spatial audio", "USB-C fast charging", "a foldable travel design", "transparency mode", "low latency mode"},
     {"Built for long flights and open offices", "Tuned for mixing and critical listening", "Made for commuting and calls", "Designed for late-night gaming sessions"}},
    {"laptops", 449, 3299,
     {"ultrabook", "gaming laptop", "mobile workstation", "2-in-1 convertible laptop", "student laptop", "creator laptop"},
     {"a 14 inch OLED display", "32 GB of memory", "a 1 TB solid state drive", "an aluminium unibody", "all-day battery life", "a backlit keyboard", "a 120 Hz display", "Thunderbolt ports", "a fingerprint reader", "a dedicated graphics card"},
     {"Light enough to carry everywhere", "Handles video editing and 3D work", "Runs demanding games at high frame rates", "A dependable machine for coursework and travel"}},
    {"keyboards", 25, 329,
     {"mechanical keyboard", "low profile keyboard", "ergonomic split keyboard", "compact 65 percent keyboard", "wireless office keyboard", "hot-swappable keyboard"},
     {"tactile brown switches", "linear red switches", "hot-swappable sockets", "PBT keycaps", "per-key RGB lighting", "a gasket mounted plate", "a rotary volume knob", "tri-mode wireless", "a padded wrist rest", "silent switches"},
     {"Quiet enough for shared offices", "A satisfying board for long writing sessions", "Compact for small desks and travel", "Built for fast, accurate gaming"}},
    {"monitors", 119, 1899,
     {"4K monitor", "ultrawide monitor", "curved gaming monitor", "portable monitor", "colour-accurate design monitor", "office monitor"},
     {"a 27 inch IPS panel", "a 144 Hz refresh rate", "HDR support", "a height adjustable stand", "USB-C power delivery", "factory colour calibration", "a built-in KVM switch", "an anti-glare coating", "a 1 ms response time", "thin bezels"},
     {"Sharp text for spreadsheets and code", "Accurate colour for photo and print work", "Smooth motion for competitive games", "A second screen that fits in a backpack"}},
    {"cameras", 199, 3899,
     {"mirrorless camera", "compact travel camera", "action camera", "instant film camera", "full-frame camera", "vlogging camera"},
     {"a 24 megapixel sensor", "in-body image stabilisation", "4K video at 60 frames", "a flip-out touchscreen", "weather sealing", "fast eye autofocus", "dual memory card slots", "a bright electronic viewfinder", "waterproof housing", "a built-in ND filter"},
     {"Small enough for a jacket pocket", "Ready for rain, dust and cold", "Made for filming yourself on the move", "A capable body for portraits and weddings"}},
    {"smart home", 15, 399,
     {"smart thermostat", "video doorbell", "smart plug", "indoor security camera", "smart light bulb", "robot vacuum"},
     {"voice assistant support", "energy usage reports", "motion detection alerts", "local video storage", "a schedule you set in the app", "colour temperature control", "automatic room mapping", "two-way audio", "night vision", "geofencing"},
     {"Cuts heating bills without touching a dial", "Shows who is at the door from anywhere", "Sets the mood for evenings and mornings", "Keeps floors clean while you are out"}},
    {"wearables", 39, 899,
     {"fitness tracker", "running watch", "smartwatch", "sleep tracking ring", "kids GPS watch", "outdoor adventure watch"},
     {"heart rate monitoring", "built-in GPS", "seven day battery life", "sleep stage tracking", "water resistance to 50 metres", "contactless payments", "blood oxygen readings", "offline music storage", "a sapphire glass face", "fall detection"},
     {"Tracks training load for marathon plans", "A subtle band for everyday health", "Built for trails, altitude and long days", "Keeps notifications on your wrist"}},
    {"speakers", 35, 1299,
     {"portable Bluetooth speaker", "soundbar", "bookshelf speakers", "smart speaker", "party speaker", "studio monitors"},
     {"deep bass", "a waterproof shell", "24 hour playtime", "stereo pairing", "Dolby Atmos", "a built-in subwoofer", "Wi-Fi streaming", "a carry strap", "room tuning", "an optical input"},
     {"Loud enough for a garden party", "Fills a living room with cinema sound", "Survives sand, rain and pool splashes", "Clear, honest sound for a home studio"}},
    {"networking", 29, 699,
     {"mesh Wi-Fi system", "Wi-Fi 7 router", "network switch", "travel router", "range extender", "network storage drive"},
     {"tri-band Wi-Fi", "multi-gigabit ports", "parental controls", "a built-in VPN server", "coverage for large homes", "automatic firmware updates", "link aggregation", "guest network isolation", "quality of service rules", "two drive bays"},
     {"Ends dead spots across three floors", "Keeps video calls stable on busy networks", "A private network in any hotel room", "Central backups for every computer at home"}},
    {"office furniture", 79, 1499,
     {"standing desk", "ergonomic office chair", "monitor arm", "desk lamp", "under-desk drawer", "laptop stand"},
     {"electric height adjustment", "adjustable lumbar support", "a breathable mesh back", "memory presets", "a solid bamboo top", "cable management trays", "a gas spring arm", "4D armrests", "a dimmable warm light", "a 120 kg load rating"},
     {"Eases back pain through long workdays", "Switches between sitting and standing in seconds", "Clears desk space for a tidy setup", "Sturdy enough for heavy dual monitors"}},
  };
  return c;
}

inline json product(uint64_t n) {
  static const char* brands[] = {"Alderon", "Kestrel", "Lumina", "Orbix", "Tessel", "Quillon",
                                 "Novaro", "Zephyra", "Marlowe", "Ibexa", "Halden", "Corvane"};
  static const char* adjectives[] = {"premium", "lightweight", "compact", "professional", "everyday", "rugged",
                                     "minimalist", "high performance", "budget friendly", "flagship"};
  static const char* series[] = {"Aero", "Pulse", "Summit", "Echo", "Vertex", "Drift", "Atlas", "Nimbus", "Forge", "Lyra"};
  std::mt19937_64 rng(n * 0x9e3779b97f4a7c15ULL + 0x1234567ULL);
  auto pick = [&](size_t count) { return size_t(rng() % count); };
  const auto& cats = categories();
  const Category& cat = cats[n % cats.size()];
  const char* brand = brands[pick(12)];
  std::string model = std::string(series[pick(10)]) + " " + std::to_string(100 + pick(90) * 10);
  size_t f1 = pick(cat.features.size()), f2 = pick(cat.features.size()), f3 = pick(cat.features.size());
  while (f2 == f1) f2 = pick(cat.features.size());
  while (f3 == f1 || f3 == f2) f3 = pick(cat.features.size());
  std::string text = std::string(brand) + " " + model + " " + adjectives[pick(10)] + " " + cat.nouns[pick(cat.nouns.size())] +
                     " with " + cat.features[f1] + ", " + cat.features[f2] + " and " + cat.features[f3] + ". " +
                     cat.uses[pick(cat.uses.size())] + ".";
  double u = double(rng() % 10000) / 10000.0;
  double price = double(long(cat.lo + (cat.hi - cat.lo) * u * u)) + 0.99;  // skewed towards the cheaper end
  double rating = double(30 + long(rng() % 21)) / 10.0;
  char id[32];
  std::snprintf(id, sizeof id, "sku-%06llu", static_cast<unsigned long long>(n + 1));
  return {{"id", id}, {"text", text},
          {"meta", {{"category", cat.name}, {"brand", brand}, {"price", price}, {"rating", rating},
                    {"in_stock", rng() % 5 != 0}, {"year", 2022 + int(rng() % 5)}}}};
}

// Where to go on loading the first `wanted` products into `c`, or `wanted` if
// there is nothing to do. Loading that was stopped part-way left the first so
// many, in order. A catalogue with any other gap was changed by its user, whose
// deletions must not be undone.
template <class Collection>
inline size_t resumeAt(const Collection& c, size_t wanted) {
  const size_t have = c.count();
  if (have == 0) return 0;
  if (have >= wanted || !c.get(product(have - 1)["id"]) || c.get(product(have)["id"])) return wanted;
  return have;
}

}  // namespace quarry::demo
