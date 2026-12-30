// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/ui/webui/dashboard/href_heal.h"

#include <string>

#include "base/values.h"
#include "testing/gtest/include/gtest/gtest.h"
#include "url/gurl.h"

namespace dashboard {
namespace {

base::Value::Dict Link(const std::string& href,
                       const std::string& text,
                       double x = 10,
                       double y = 10) {
  base::Value::Dict bounds;
  bounds.Set("x", x);
  bounds.Set("y", y);
  bounds.Set("w", 80.0);
  bounds.Set("h", 20.0);
  base::Value::Dict locator;
  locator.Set("type", "LINK_TEXT");
  locator.Set("value", text);
  base::Value::List locators;
  locators.Append(std::move(locator));
  base::Value::Dict selectors;
  selectors.Set("locators", std::move(locators));
  base::Value::Dict element;
  element.Set("href", href);
  element.Set("text", text);
  element.Set("bounds", std::move(bounds));
  element.Set("selectors", std::move(selectors));
  return element;
}

base::Value::Dict PageMap(base::Value::List elements) {
  base::Value::Dict frame;
  frame.Set("elements", std::move(elements));
  base::Value::List frames;
  frames.Append(std::move(frame));
  base::Value::Dict map;
  map.Set("frames", std::move(frames));
  return map;
}

HrefHealQuery Query(const std::string& url, const std::string& text = "") {
  HrefHealQuery q;
  q.expected_url = GURL(url);
  if (!text.empty()) {
    q.texts.push_back(text);
  }
  return q;
}

TEST(HrefHealTest, NormalizeIgnoresNoise) {
  EXPECT_EQ(NormalizeUrlForHrefHeal(GURL("https://www.shop.com/cart/")),
            NormalizeUrlForHrefHeal(GURL("http://shop.com/cart#top")));
  EXPECT_EQ(NormalizeUrlForHrefHeal(
                GURL("https://shop.com/a?b=2&utm_source=x&a=1&gclid=z")),
            "shop.com/a?a=1&b=2");
  EXPECT_NE(NormalizeUrlForHrefHeal(GURL("https://shop.com/a?page=2")),
            NormalizeUrlForHrefHeal(GURL("https://shop.com/a?page=3")));
  EXPECT_EQ(NormalizeUrlForHrefHeal(GURL("mailto:a@b.com")), "");
}

TEST(HrefHealTest, PatternAllowsOnlyIdSegmentsToDiffer) {
  EXPECT_TRUE(HrefPatternMatches(GURL("https://shop.com/item/123"),
                                 GURL("https://shop.com/item/456")));
  EXPECT_TRUE(HrefPatternMatches(
      GURL("https://shop.com/order/9f8e7d6c5b4a"),
      GURL("https://shop.com/order/0a1b2c3d4e5f")));
  EXPECT_FALSE(HrefPatternMatches(GURL("https://shop.com/item/123"),
                                  GURL("https://shop.com/help/123")));
  EXPECT_FALSE(HrefPatternMatches(GURL("https://shop.com/item/123"),
                                  GURL("https://other.com/item/123")));
  EXPECT_FALSE(HrefPatternMatches(GURL("https://shop.com/item/123"),
                                  GURL("https://shop.com/item/123/reviews")));
  EXPECT_FALSE(HrefPatternMatches(GURL("https://shop.com/cart"),
                                  GURL("https://shop.com/help")));
}

TEST(HrefHealTest, PicksExactMatchOverPattern) {
  base::Value::List elements;
  elements.Append(Link("https://shop.com/item/999", "Other"));
  elements.Append(Link("https://shop.com/item/123", "Blue shoes"));
  elements.Append(Link("https://shop.com/help", "Help"));
  auto pick = PickHrefHealTarget(PageMap(std::move(elements)),
                                 Query("https://shop.com/item/123"));
  ASSERT_TRUE(pick);
  EXPECT_TRUE(pick->exact);
  EXPECT_EQ(pick->href, "https://shop.com/item/123");
}

TEST(HrefHealTest, SameDestinationTwiceIsNotAmbiguous) {
  base::Value::List elements;
  elements.Append(Link("https://shop.com/", "Logo"));
  elements.Append(Link("https://www.shop.com/#top", "Home"));
  auto pick = PickHrefHealTarget(PageMap(std::move(elements)),
                                 Query("https://shop.com/", "home"));
  ASSERT_TRUE(pick);
  EXPECT_EQ(pick->element.FindString("text") ? *pick->element.FindString("text")
                                             : "",
            "Home");
}

TEST(HrefHealTest, RefusesToGuessBetweenPatternMatches) {
  base::Value::List elements;
  elements.Append(Link("https://shop.com/item/1", "Red hat"));
  elements.Append(Link("https://shop.com/item/2", "Green hat"));
  EXPECT_FALSE(PickHrefHealTarget(PageMap(elements.Clone()),
                                  Query("https://shop.com/item/77")));
  // The recorded link text settles it.
  auto pick = PickHrefHealTarget(PageMap(std::move(elements)),
                                 Query("https://shop.com/item/77", "green hat"));
  ASSERT_TRUE(pick);
  EXPECT_FALSE(pick->exact);
  EXPECT_EQ(pick->href, "https://shop.com/item/2");
}

TEST(HrefHealTest, NoMatchNoPick) {
  base::Value::List elements;
  elements.Append(Link("https://shop.com/help", "Help"));
  EXPECT_FALSE(PickHrefHealTarget(PageMap(std::move(elements)),
                                  Query("https://shop.com/cart")));
}

TEST(HrefHealTest, SkipsDisabledLinks) {
  base::Value::List elements;
  base::Value::Dict disabled = Link("https://shop.com/cart", "Cart");
  disabled.Set("disabled", true);
  elements.Append(std::move(disabled));
  EXPECT_FALSE(PickHrefHealTarget(PageMap(std::move(elements)),
                                  Query("https://shop.com/cart")));
}

TEST(HrefHealTest, QueryReadsTextsAndPointFromStep) {
  base::Value::List locators;
  locators.Append(
      base::Value::Dict().Set("type", "LINK_TEXT").Set("value", " Checkout "));
  locators.Append(base::Value::Dict()
                      .Set("type", "VISUAL_COORDS")
                      .Set("value", "{\"x\":40,\"y\":90}"));
  base::Value::Dict step;
  step.Set("action", "click");
  step.Set("params", base::Value::Dict().Set("locators", std::move(locators)));
  HrefHealQuery q = BuildHrefHealQuery(step, GURL("https://shop.com/checkout"));
  ASSERT_EQ(q.texts.size(), 1u);
  EXPECT_EQ(q.texts[0], "checkout");
  ASSERT_TRUE(q.recorded_point);
  EXPECT_EQ(q.recorded_point->x(), 40);
  EXPECT_EQ(q.recorded_point->y(), 90);
}

TEST(HrefHealTest, LandedAcceptsPatternDestination) {
  EXPECT_TRUE(HrefHealLanded(GURL("https://shop.com/item/123"),
                             GURL("https://www.shop.com/item/123/")));
  EXPECT_TRUE(HrefHealLanded(GURL("https://shop.com/item/123"),
                             GURL("https://shop.com/item/456")));
  EXPECT_FALSE(HrefHealLanded(GURL("https://shop.com/item/123"),
                              GURL("https://shop.com/cart")));
}

TEST(HrefHealTest, ClickActionUsesElementLocators) {
  HrefHealPick pick;
  pick.element = Link("https://shop.com/cart", "Cart");
  pick.element.Set("frameId", "frame-1");
  base::Value::Dict action = BuildHrefHealClickAction(pick);
  EXPECT_EQ(*action.FindString("action"), "click");
  const base::Value::Dict* params = action.FindDict("params");
  ASSERT_TRUE(params);
  ASSERT_TRUE(params->FindList("locators"));
  EXPECT_EQ(params->FindList("locators")->size(), 1u);
  EXPECT_EQ(*params->FindString("frame_id"), "frame-1");
}

}  // namespace
}  // namespace dashboard
