#include "services/photo_type_match.h"

#include <cctype>
#include <cstring>

namespace services::photo {

namespace {

constexpr size_t kMaxNorm = 160;

/** Lowercase letters and digits only ("Boeing 747-121" -> "boeing747121"). */
void normalize(const char* in, size_t in_len, char* out, size_t out_len) {
  size_t n = 0;
  for (size_t i = 0; i < in_len && in[i] != '\0' && n + 1 < out_len; ++i) {
    const unsigned char c = static_cast<unsigned char>(in[i]);
    if (isalnum(c)) {
      out[n++] = static_cast<char>(tolower(c));
    }
  }
  out[n] = '\0';
}

bool hasDigit(const char* s) {
  for (; *s != '\0'; ++s) {
    if (isdigit(static_cast<unsigned char>(*s))) {
      return true;
    }
  }
  return false;
}

bool hasAlpha(const char* s) {
  for (; *s != '\0'; ++s) {
    if (isalpha(static_cast<unsigned char>(*s))) {
      return true;
    }
  }
  return false;
}

/** A model-number key worth testing: letters+digits ("pa28", "m20") or 3+ digits. */
bool usableNumberKey(const char* k) {
  const size_t len = strlen(k);
  if (!hasDigit(k)) {
    return false;
  }
  return hasAlpha(k) ? len >= 2 : len >= 3;
}

// Maker words that are also common caption words (airline names etc.): never enough
// on their own; the model has to match instead.
const char* const kWeakMakers[] = {
    "american", "british", "united",  "general", "national", "international", "north",
    "southern", "northern", "western", "eastern", "aero",    "aviation",      "aircraft",
    "airlines", "pacific",  "atlantic", "royal",   "delta",   "alaska",        "air",
    "military", "private"};

// Makers that built, sold or took over each other's lines, as the photo sites spell
// them ('|'-separated, normalized).
const char* const kMakerGroups[] = {
    "aerospatiale|eurocopter|airbushelicopters|sudaviation|mbb|messerschmitt|atr",
    "beech|raytheon|hawker|textron",
    "canadair|bombardier|learjet",
    "mcdonnell|douglas|boeing|hughes|mdhelicopters|stearman",
    "cessna|reims|textron",
    "grumman|gulfstream|iai|israel",
    "rockwell|northamerican|aerocommander|twincommander|commander",
    "agusta|agustawestland|leonardo|westland",
    "sikorsky|lockheed|pzl|schweizer",
    "fairchild|swearingen|dornier|saab",
    "socata|daher|morane",
    "embraer|neiva",
    "bellanca|americanchampion|champion|aeronca",
    "avro|britishaerospace|bae|hawkersiddeley|scottish",
    "bell|textron|agusta",
    "dassault|breguet",
    "pilatus|brittennorman",
    "dehavilland|dhc|viking|bombardier",
    "erco|ercoupe|alon|forney|aircoupe|mooney",
    "diamond|hoffmann",
};

bool isWeakMaker(const char* m) {
  for (const char* w : kWeakMakers) {
    if (strcmp(m, w) == 0) {
      return true;
    }
  }
  return false;
}

/** The maker, or a maker from its group, appears in the caption. */
bool makerInCaption(const char* maker, const char* caption) {
  if (strstr(caption, maker) != nullptr) {
    return true;
  }
  const size_t mlen = strlen(maker);
  for (const char* group : kMakerGroups) {
    // Is `maker` one of this group's items?
    bool member = false;
    for (const char* p = group; *p != '\0';) {
      const char* bar = strchr(p, '|');
      const size_t len = bar != nullptr ? static_cast<size_t>(bar - p) : strlen(p);
      if (len == mlen && strncmp(p, maker, len) == 0) {
        member = true;
        break;
      }
      p = bar != nullptr ? bar + 1 : p + len;
    }
    if (!member) {
      continue;
    }
    for (const char* p = group; *p != '\0';) {
      const char* bar = strchr(p, '|');
      const size_t len = bar != nullptr ? static_cast<size_t>(bar - p) : strlen(p);
      char item[32];
      if (len < sizeof(item)) {
        memcpy(item, p, len);
        item[len] = '\0';
        if (strstr(caption, item) != nullptr) {
          return true;
        }
      }
      p = bar != nullptr ? bar + 1 : p + len;
    }
  }
  return false;
}

// Model words too generic to prove anything.
const char* const kGenericWords[] = {"super",    "turbo",   "special",  "series",   "model",
                                     "aircraft", "regional", "standard", "executive", "freighter",
                                     "combi",    "light",   "utility",  "trainer",  "sport",
                                     "military", "private", "long",     "wing",     "short",
                                     "range",    "cargo",   "jetliner", "airliner", "helicopter",
                                     "twin",     "single",  "engine",   "business"};

bool isGenericWord(const char* w) {
  for (const char* g : kGenericWords) {
    if (strcmp(w, g) == 0) {
      return true;
    }
  }
  return false;
}

}  // namespace

bool captionMatchesType(const char* caption, const char* type_desc) {
  if (caption == nullptr || type_desc == nullptr || caption[0] == '\0' ||
      type_desc[0] == '\0') {
    return true;
  }
  char cap[kMaxNorm];
  normalize(caption, strlen(caption), cap, sizeof(cap));
  if (cap[0] == '\0') {
    return true;
  }

  if (strchr(type_desc, ' ') == nullptr) {
    return true;  // a one-word description ("Motorglider") names no maker or model
  }
  bool any_key = false;
  bool first = true;
  const char* p = type_desc;
  while (*p != '\0') {
    // Next word: split on spaces, '/', ',' and brackets.
    while (*p == ' ' || *p == '/' || *p == ',' || *p == '(' || *p == ')') {
      ++p;
    }
    const char* start = p;
    while (*p != '\0' && *p != ' ' && *p != '/' && *p != ',' && *p != '(' && *p != ')') {
      ++p;
    }
    const size_t wlen = static_cast<size_t>(p - start);
    if (wlen == 0) {
      continue;
    }
    char word[48];
    normalize(start, wlen, word, sizeof(word));
    if (word[0] == '\0') {
      continue;
    }
    if (first) {
      first = false;
      if (strlen(word) >= 4 && !isWeakMaker(word)) {
        any_key = true;
        if (makerInCaption(word, cap)) {
          return true;
        }
      }
      continue;
    }
    if (usableNumberKey(word)) {
      any_key = true;
      if (strstr(cap, word) != nullptr) {
        return true;
      }
      // "PA-28-181" -> "pa28" and its dash parts ("28", "181").
      char parts[4][16] = {};
      int count = 0;
      const char* q = start;
      const char* end = start + wlen;
      while (q < end && count < 4) {
        const char* dash = static_cast<const char*>(memchr(q, '-', static_cast<size_t>(end - q)));
        const char* stop = dash != nullptr ? dash : end;
        normalize(q, static_cast<size_t>(stop - q), parts[count], sizeof(parts[0]));
        if (parts[count][0] != '\0') {
          ++count;
        }
        q = dash != nullptr ? dash + 1 : end;
      }
      if (count >= 2) {
        char joined[32];
        strncpy(joined, parts[0], sizeof(joined) - 1);
        joined[sizeof(joined) - 1] = '\0';
        strncat(joined, parts[1], sizeof(joined) - strlen(joined) - 1);
        if (usableNumberKey(joined) && strstr(cap, joined) != nullptr) {
          return true;
        }
        for (int i = 0; i < count; ++i) {
          if (usableNumberKey(parts[i]) && strstr(cap, parts[i]) != nullptr) {
            return true;
          }
        }
      }
      continue;
    }
    if (!hasDigit(word) && strlen(word) >= 5 && !isGenericWord(word)) {
      any_key = true;
      if (strstr(cap, word) != nullptr) {
        return true;
      }
    }
  }
  // Nothing to compare (e.g. a one-word description): no grounds to reject.
  return !any_key;
}

void planespottersCaption(const char* link, char* out, size_t out_len) {
  if (out == nullptr || out_len == 0) {
    return;
  }
  out[0] = '\0';
  if (link == nullptr) {
    return;
  }
  const char* photo = strstr(link, "/photo/");
  if (photo == nullptr) {
    return;
  }
  const char* slug = strchr(photo + 7, '/');  // after the photo id
  if (slug == nullptr) {
    return;
  }
  ++slug;
  const char* dash = strchr(slug, '-');
  if (dash == nullptr) {
    return;
  }
  slug = dash + 1;  // drop the registration's first token
  size_t n = 0;
  for (; slug[n] != '\0' && slug[n] != '?' && slug[n] != '#' && n + 1 < out_len; ++n) {
    out[n] = slug[n];
  }
  out[n] = '\0';
}

}  // namespace services::photo
