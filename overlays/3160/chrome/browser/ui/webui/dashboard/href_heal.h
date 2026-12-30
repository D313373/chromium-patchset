// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CHROME_BROWSER_UI_WEBUI_DASHBOARD_HREF_HEAL_H_
#define CHROME_BROWSER_UI_WEBUI_DASHBOARD_HREF_HEAL_H_

#include <optional>
#include <string>
#include <vector>

#include "base/values.h"
#include "ui/gfx/geometry/point_f.h"
#include "url/gurl.h"

namespace dashboard {

// Href heal: when a recorded click can no longer find its element, look for a
// link on the page that goes where that click went last time (the next step's
// contextUrl) and click that instead. It ignores markup and style changes;
// only a change in the destination URL defeats it. No model call.

// What the failed click was after.
struct HrefHealQuery {
  HrefHealQuery();
  HrefHealQuery(const HrefHealQuery&);
  HrefHealQuery& operator=(const HrefHealQuery&);
  ~HrefHealQuery();

  GURL expected_url;               // The next step's contextUrl.
  std::vector<std::string> texts;  // Link text / labels the step recorded.
  std::optional<gfx::PointF> recorded_point;  // Where it clicked last time.
};

// The page-map element chosen to click.
struct HrefHealPick {
  HrefHealPick();
  HrefHealPick(HrefHealPick&&);
  HrefHealPick& operator=(HrefHealPick&&);
  ~HrefHealPick();

  base::Value::Dict element;
  std::string href;
  bool exact = false;  // False: matched with differing ID-like segments.
};

// host + path + query, ignoring scheme, fragment, "www.", a trailing slash
// and tracking parameters (utm_*, gclid, fbclid, ...). Empty if not http(s).
std::string NormalizeUrlForHrefHeal(const GURL& url);

// Same host and path shape, where differing path segments are both ID-like
// (/item/123 vs /item/456). Query strings are ignored.
bool HrefPatternMatches(const GURL& expected, const GURL& candidate);

// True when |current| is the destination (exactly, or by pattern).
bool HrefHealLanded(const GURL& expected, const GURL& current);

// Reads link text, labels and the recorded click point from a timeline step.
HrefHealQuery BuildHrefHealQuery(const base::Value::Dict& failed_action,
                                 const GURL& expected_url);

// Picks the link to click from a page map (frames[].elements and
// frames[].shadowRoots[].elements, each with "href"). Returns nothing when no
// link fits, or when several different destinations fit equally well:
// guessing between /item/1 and /item/2 would be worse than failing.
std::optional<HrefHealPick> PickHrefHealTarget(const base::Value::Dict& page_map,
                                               const HrefHealQuery& query);

// A click action for |pick|, using the element's own locator bundle so it
// runs through the normal click engine and routing.
base::Value::Dict BuildHrefHealClickAction(const HrefHealPick& pick);

}  // namespace dashboard

#endif  // CHROME_BROWSER_UI_WEBUI_DASHBOARD_HREF_HEAL_H_
