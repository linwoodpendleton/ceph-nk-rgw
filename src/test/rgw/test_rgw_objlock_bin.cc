// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab ft=cpp

#include "rgw_object_lock.h"
#include "rgw_xml.h"
#include <gtest/gtest.h>
#include <chrono>
#include <string>

using namespace std::chrono_literals;
namespace bin = rgw::objlock_bin;

static RGWObjectLock parse_lock(const std::string& xml)
{
  RGWXMLDecoder::XMLParser parser;
  EXPECT_TRUE(parser.init());
  EXPECT_TRUE(parser.parse(xml.c_str(), xml.size(), 1));
  RGWObjectLock lock;
  RGWXMLDecoder::decode_xml("ObjectLockConfiguration", lock, &parser, true);
  return lock;
}

static RGWObjectLock lock_days(int days, const char* mode = "GOVERNANCE")
{
  return parse_lock(std::string("<ObjectLockConfiguration>"
      "<ObjectLockEnabled>Enabled</ObjectLockEnabled><Rule><DefaultRetention>"
      "<Mode>") + mode + "</Mode><Days>" + std::to_string(days) +
      "</Days></DefaultRetention></Rule></ObjectLockConfiguration>");
}

static RGWObjectLock lock_years(int years)
{
  return parse_lock("<ObjectLockConfiguration>"
      "<ObjectLockEnabled>Enabled</ObjectLockEnabled><Rule><DefaultRetention>"
      "<Mode>COMPLIANCE</Mode><Years>" + std::to_string(years) +
      "</Years></DefaultRetention></Rule></ObjectLockConfiguration>");
}

static RGWObjectLock lock_no_rule()
{
  return parse_lock("<ObjectLockConfiguration>"
      "<ObjectLockEnabled>Enabled</ObjectLockEnabled></ObjectLockConfiguration>");
}

static const ceph::real_time now = ceph::real_clock::now();
static constexpr ceph::timespan slack = 60s;

TEST(ObjlockBin, NoncurrentWithoutRetentionGetsCompliance)
{
  auto r = bin::retention_when_noncurrent(lock_days(30), nullptr, now, slack);
  ASSERT_TRUE(r);
  EXPECT_EQ("COMPLIANCE", r->get_mode());
  EXPECT_EQ(now + std::chrono::days(30), r->get_retain_until_date());
}

TEST(ObjlockBin, NoncurrentGovernanceBecomesCompliance)
{
  // default retention from upload time (mtime + 30d, GOVERNANCE) ends
  // before now + 30d
  RGWObjectRetention old("GOVERNANCE", now + std::chrono::days(10));
  auto r = bin::retention_when_noncurrent(lock_days(30), &old, now, slack);
  ASSERT_TRUE(r);
  EXPECT_EQ("COMPLIANCE", r->get_mode());
  EXPECT_EQ(now + std::chrono::days(30), r->get_retain_until_date());
}

TEST(ObjlockBin, NoncurrentKeepsLongerDate)
{
  RGWObjectRetention old("GOVERNANCE", now + std::chrono::days(90));
  auto r = bin::retention_when_noncurrent(lock_days(30), &old, now, slack);
  ASSERT_TRUE(r);
  EXPECT_EQ("COMPLIANCE", r->get_mode());
  EXPECT_EQ(now + std::chrono::days(90), r->get_retain_until_date());
}

TEST(ObjlockBin, NoncurrentAlreadyCovered)
{
  RGWObjectRetention longer("COMPLIANCE", now + std::chrono::days(31));
  EXPECT_FALSE(bin::retention_when_noncurrent(lock_days(30), &longer, now, slack));
  // set moments ago by a concurrent request: within slack, not rewritten
  RGWObjectRetention recent("COMPLIANCE", now + std::chrono::days(30) - 30s);
  EXPECT_FALSE(bin::retention_when_noncurrent(lock_days(30), &recent, now, slack));
  // an old lock is extended
  RGWObjectRetention old("COMPLIANCE", now + std::chrono::days(1));
  auto r = bin::retention_when_noncurrent(lock_days(30), &old, now, slack);
  ASSERT_TRUE(r);
  EXPECT_EQ(now + std::chrono::days(30), r->get_retain_until_date());
  // expired
  RGWObjectRetention expired("COMPLIANCE", now - std::chrono::days(1));
  r = bin::retention_when_noncurrent(lock_days(30), &expired, now, slack);
  ASSERT_TRUE(r);
  EXPECT_EQ(now + std::chrono::days(30), r->get_retain_until_date());
}

TEST(ObjlockBin, NoDefaultRuleNoChange)
{
  EXPECT_FALSE(bin::retention_when_noncurrent(lock_no_rule(), nullptr, now, slack));
}

TEST(ObjlockBin, Years)
{
  auto r = bin::retention_when_noncurrent(lock_years(1), nullptr, now, slack);
  ASSERT_TRUE(r);
  EXPECT_EQ(now + std::chrono::years(1), r->get_retain_until_date());
}

TEST(ObjlockBin, LowerDefaultRetention)
{
  EXPECT_TRUE(bin::lowers_default_retention(lock_days(30), lock_days(1), now));
  EXPECT_TRUE(bin::lowers_default_retention(lock_days(30), lock_days(29), now));
  EXPECT_TRUE(bin::lowers_default_retention(lock_days(30), lock_no_rule(), now));
  EXPECT_TRUE(bin::lowers_default_retention(lock_years(1), lock_days(300), now));
  EXPECT_FALSE(bin::lowers_default_retention(lock_days(30), lock_days(30), now));
  EXPECT_FALSE(bin::lowers_default_retention(lock_days(30), lock_days(31), now));
  EXPECT_FALSE(bin::lowers_default_retention(lock_days(30), lock_years(1), now));
  // the mode is not part of it: the bin lock is always COMPLIANCE
  EXPECT_FALSE(bin::lowers_default_retention(lock_days(30, "COMPLIANCE"),
                                             lock_days(30, "GOVERNANCE"), now));
  // no default yet: anything
  EXPECT_FALSE(bin::lowers_default_retention(lock_no_rule(), lock_days(1), now));
  EXPECT_FALSE(bin::lowers_default_retention(lock_no_rule(), lock_no_rule(), now));
}

TEST(ObjlockBin, ClientRetentionCap)
{
  constexpr ceph::timespan skew = 15min;
  const auto l = lock_days(30);
  EXPECT_TRUE(bin::retention_within_default(l, now + 1h, now, skew));
  EXPECT_TRUE(bin::retention_within_default(l, now + std::chrono::days(30), now, skew));
  EXPECT_TRUE(bin::retention_within_default(l, now + std::chrono::days(30) + 10min, now, skew));
  EXPECT_FALSE(bin::retention_within_default(l, now + std::chrono::days(30) + 16min, now, skew));
  EXPECT_FALSE(bin::retention_within_default(l, now + std::chrono::days(3650), now, skew));
  // no default retention: unchanged behaviour
  EXPECT_TRUE(bin::retention_within_default(lock_no_rule(),
                                            now + std::chrono::days(3650), now, skew));
}
