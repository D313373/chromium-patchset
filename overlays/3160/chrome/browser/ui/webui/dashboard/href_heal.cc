// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/ui/webui/dashboard/href_heal.h"

#include <algorithm>
#include <cmath>
#include <set>
#include <string_view>
#include <utility>

#include "base/json/json_reader.h"
#include "base/memory/raw_ptr.h"
#include "base/strings/string_split.h"
#include "base/strings/string_util.h"

namespace dashboard {

HrefHealQuery::HrefHealQuery() = default;
HrefHealQuery::HrefHealQuery(const HrefHealQuery&) = default;
HrefHealQuery& HrefHealQuery::operator=(const HrefHealQuery&) = default;
HrefHealQuery::~HrefHealQuery() = default;

HrefHealPick::HrefHealPick() = default;
HrefHealPick::HrefHealPick(HrefHealPick&&) = default;
HrefHealPick& HrefHealPick::operator=(HrefHealPick&&) = default;
HrefHealPick::~HrefHealPick() = default;

namespace {

bool IsTrackingParam(std::string_view key) {
  return base::StartsWith(key, "utm_") || key == "gclid" || key == "fbclid" ||
         key == "msclkid" || key == "dclid" || key == "yclid" ||
         key == "_ga" || key == "_gl" || key == "mc_cid" || key == "mc_eid";
}

std::string HostWithoutWww(const GURL& url) {
  std::string host(url.host());
  if (base::StartsWith(host, "www.")) {
    host.erase(0, 4);
  }
  return host;
}

std::vector<std::string> PathSegments(const GURL& url) {
  return base::SplitString(url.path(), "/", base::TRIM_WHITESPACE,
                           base::SPLIT_WANT_NONEMPTY);
}

// 12345, a uuid or hash, or a slug carrying a number (item-12345).
bool LooksLikeId(std::string_view seg) {
  if (seg.empty()) {
    return false;
  }
  size_t digits = 0;
  size_t hexish = 0;
  for (char c : seg) {
    if (base::IsAsciiDigit(c)) {
      ++digits;
    }
    if (base::IsHexDigit(c) || c == '-') {
      ++hexish;
    }
  }
  if (digits == seg.size()) {
    return true;
  }
  if (seg.size() >= 8 && hexish == seg.size() && digits > 0) {
    return true;
  }
  return digits >= 3 && seg.size() >= 6;
}

std::string LowerTrim(std::string_view s) {
  std::string out = base::ToLowerASCII(s);
  base::TrimWhitespaceASCII(out, base::TRIM_ALL, &out);
  return out;
}

int TextScore(const base::Value::Dict& element,
              const std::vector<std::string>& texts) {
  int best = 0;
  for (const char* key : {"text", "accessibilityName"}) {
    const std::string* value = element.FindString(key);
    if (!value) {
      continue;
    }
    const std::string have = LowerTrim(*value);
    if (have.empty()) {
      continue;
    }
    for (const std::string& want : texts) {
      if (have == want) {
        return 2;
      }
      if (want.size() >= 3 && have.size() >= 3 &&
          (have.find(want) != std::string::npos ||
           want.find(have) != std::string::npos)) {
        best = 1;
      }
    }
  }
  return best;
}

struct Candidate {
  raw_ptr<const base::Value::Dict> element = nullptr;
  std::string href;
  std::string normalized;
  bool exact = false;
  int text_score = 0;
  bool visible = false;
  double distance = 0.0;
};

void CollectElements(const base::Value::List* list,
                     std::vector<const base::Value::Dict*>* out) {
  if (!list) {
    return;
  }
  for (const base::Value& v : *list) {
    if (const base::Value::Dict* d = v.GetIfDict()) {
      out->push_back(d);
    }
  }
}

// Better candidate first.
bool Better(const Candidate& a, const Candidate& b) {
  if (a.exact != b.exact) {
    return a.exact;
  }
  if (a.text_score != b.text_score) {
    return a.text_score > b.text_score;
  }
  if (a.visible != b.visible) {
    return a.visible;
  }
  return a.distance < b.distance;
}

void AppendLocatorTexts(const base::Value::List* locators,
                        std::vector<std::string>* texts,
                        std::optional<gfx::PointF>* point) {
  if (!locators) {
    return;
  }
  for (const base::Value& v : *locators) {
    const base::Value::Dict* loc = v.GetIfDict();
    if (!loc) {
      continue;
    }
    const std::string* type = loc->FindString("type");
    const std::string* value = loc->FindString("value");
    if (!type || !value || value->empty()) {
      continue;
    }
    if (*type == "LINK_TEXT" || *type == "PARTIAL_LINK_TEXT" ||
        *type == "TEXT_CONTENT" || *type == "ACCESSIBILITY_NAME") {
      const std::string text = LowerTrim(*value);
      if (!text.empty() &&
          std::find(texts->begin(), texts->end(), text) == texts->end()) {
        texts->push_back(text);
      }
    } else if (*type == "VISUAL_COORDS" && !point->has_value()) {
      std::optional<base::Value> parsed =
          base::JSONReader::Read(*value, base::JSON_PARSE_CHROMIUM_EXTENSIONS);
      if (parsed && parsed->is_dict()) {
        const std::optional<double> x = parsed->GetDict().FindDouble("x");
        const std::optional<double> y = parsed->GetDict().FindDouble("y");
        if (x && y) {
          *point = gfx::PointF(*x, *y);
        }
      }
    }
  }
}

}  // namespace

std::string NormalizeUrlForHrefHeal(const GURL& url) {
  if (!url.is_valid() || !url.SchemeIsHTTPOrHTTPS()) {
    return std::string();
  }
  std::string path(url.path());
  while (path.size() > 1 && path.back() == '/') {
    path.pop_back();
  }
  if (path == "/") {
    path.clear();
  }
  std::vector<std::string> params;
  if (url.has_query()) {
    for (const std::string& part :
         base::SplitString(url.query(), "&", base::TRIM_WHITESPACE,
                           base::SPLIT_WANT_NONEMPTY)) {
      const std::string key = part.substr(0, part.find('='));
      if (!IsTrackingParam(key)) {
        params.push_back(part);
      }
    }
  }
  std::sort(params.begin(), params.end());
  std::string out = HostWithoutWww(url) + path;
  if (!params.empty()) {
    out += "?" + base::JoinString(params, "&");
  }
  return out;
}

bool HrefPatternMatches(const GURL& expected, const GURL& candidate) {
  if (!expected.is_valid() || !candidate.is_valid() ||
      !expected.SchemeIsHTTPOrHTTPS() || !candidate.SchemeIsHTTPOrHTTPS() ||
      HostWithoutWww(expected) != HostWithoutWww(candidate)) {
    return false;
  }
  const std::vector<std::string> a = PathSegments(expected);
  const std::vector<std::string> b = PathSegments(candidate);
  if (a.size() != b.size()) {
    return false;
  }
  for (size_t i = 0; i < a.size(); ++i) {
    if (a[i] != b[i] && !(LooksLikeId(a[i]) && LooksLikeId(b[i]))) {
      return false;
    }
  }
  return true;
}

bool HrefHealLanded(const GURL& expected, const GURL& current) {
  const std::string want = NormalizeUrlForHrefHeal(expected);
  return (!want.empty() && want == NormalizeUrlForHrefHeal(current)) ||
         HrefPatternMatches(expected, current);
}

HrefHealQuery BuildHrefHealQuery(const base::Value::Dict& failed_action,
                                 const GURL& expected_url) {
  HrefHealQuery query;
  query.expected_url = expected_url;
  const base::Value::Dict* params = failed_action.FindDict("params");
  for (const base::Value::Dict* source : {&failed_action, params}) {
    if (!source) {
      continue;
    }
    AppendLocatorTexts(source->FindList("locators"), &query.texts,
                       &query.recorded_point);
    if (const base::Value::Dict* single = source->FindDict("locator")) {
      base::Value::List one;
      one.Append(single->Clone());
      AppendLocatorTexts(&one, &query.texts, &query.recorded_point);
    }
    if (!query.recorded_point) {
      const base::Value::Dict* coords = source->FindDict("coordinates");
      if (coords) {
        const std::optional<double> x = coords->FindDouble("x");
        const std::optional<double> y = coords->FindDouble("y");
        if (x && y) {
          query.recorded_point = gfx::PointF(*x, *y);
        }
      }
    }
  }
  return query;
}

std::optional<HrefHealPick> PickHrefHealTarget(const base::Value::Dict& page_map,
                                               const HrefHealQuery& query) {
  const std::string want = NormalizeUrlForHrefHeal(query.expected_url);
  if (want.empty()) {
    return std::nullopt;
  }

  std::vector<const base::Value::Dict*> elements;
  if (const base::Value::List* frames = page_map.FindList("frames")) {
    for (const base::Value& f : *frames) {
      const base::Value::Dict* frame = f.GetIfDict();
      if (!frame) {
        continue;
      }
      CollectElements(frame->FindList("elements"), &elements);
      if (const base::Value::List* roots = frame->FindList("shadowRoots")) {
        for (const base::Value& r : *roots) {
          if (const base::Value::Dict* root = r.GetIfDict()) {
            CollectElements(root->FindList("elements"), &elements);
          }
        }
      }
    }
  }

  std::vector<Candidate> candidates;
  for (const base::Value::Dict* element : elements) {
    const std::string* href = element->FindString("href");
    if (!href || href->empty() ||
        element->FindBool("disabled").value_or(false)) {
      continue;
    }
    const GURL url(*href);
    Candidate c;
    c.normalized = NormalizeUrlForHrefHeal(url);
    if (c.normalized.empty()) {
      continue;
    }
    c.exact = c.normalized == want;
    if (!c.exact && !HrefPatternMatches(query.expected_url, url)) {
      continue;
    }
    c.element = element;
    c.href = *href;
    c.text_score = TextScore(*element, query.texts);
    double cx = 0, cy = 0;
    if (const base::Value::Dict* b = element->FindDict("bounds")) {
      const double w = b->FindDouble("w").value_or(0);
      const double h = b->FindDouble("h").value_or(0);
      c.visible = w > 0 && h > 0;
      cx = b->FindDouble("x").value_or(0) + w / 2;
      cy = b->FindDouble("y").value_or(0) + h / 2;
    }
    c.distance = query.recorded_point
                     ? std::hypot(cx - query.recorded_point->x(),
                                  cy - query.recorded_point->y())
                     : 0.0;
    candidates.push_back(std::move(c));
  }
  if (candidates.empty()) {
    return std::nullopt;
  }
  std::sort(candidates.begin(), candidates.end(), Better);
  const Candidate& best = candidates.front();

  // Several links to the same destination (logo + nav) are fine. Different
  // destinations that fit equally well are a guess: refuse it.
  if (!best.exact) {
    std::set<std::string> rivals;
    for (const Candidate& c : candidates) {
      if (!c.exact && c.text_score == best.text_score) {
        rivals.insert(c.normalized);
      }
    }
    if (rivals.size() > 1) {
      return std::nullopt;
    }
  }

  HrefHealPick pick;
  pick.element = best.element->Clone();
  pick.href = best.href;
  pick.exact = best.exact;
  return pick;
}

base::Value::Dict BuildHrefHealClickAction(const HrefHealPick& pick) {
  base::Value::Dict action;
  action.Set("action", "click");
  base::Value::Dict params;
  if (const base::Value::Dict* selectors = pick.element.FindDict("selectors")) {
    if (const base::Value::List* locators = selectors->FindList("locators")) {
      params.Set("locators", locators->Clone());
    }
  }
  if (const std::string* frame = pick.element.FindString("frameId");
      frame && !frame->empty()) {
    params.Set("frame_id", *frame);
  }
  action.Set("params", std::move(params));
  return action;
}

}  // namespace dashboard
