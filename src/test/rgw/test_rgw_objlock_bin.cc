// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab ft=cpp

#include "rgw_object_lock.h"
#include "rgw_xml.h"
#include <gtest/gtest.h>
#include <chrono>
#include <limits>
#include <optional>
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

static RGWObjectLock lock_years(int years, const char* mode = "COMPLIANCE")
{
  return parse_lock(std::string("<ObjectLockConfiguration>"
      "<ObjectLockEnabled>Enabled</ObjectLockEnabled><Rule><DefaultRetention>"
      "<Mode>") + mode + "</Mode><Years>" + std::to_string(years) +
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
  EXPECT_TRUE(bin::lowers_default_retention(lock_days(30), lock_days(1)));
  EXPECT_TRUE(bin::lowers_default_retention(lock_days(30), lock_days(29)));
  EXPECT_TRUE(bin::lowers_default_retention(lock_days(30), lock_no_rule()));
  EXPECT_TRUE(bin::lowers_default_retention(lock_years(1), lock_days(300)));
  EXPECT_FALSE(bin::lowers_default_retention(lock_days(30), lock_days(30)));
  EXPECT_FALSE(bin::lowers_default_retention(lock_days(30), lock_days(31)));
  EXPECT_FALSE(bin::lowers_default_retention(lock_days(30), lock_years(1)));
  // the mode is not part of the period (lock_config_change_refused()
  // refuses COMPLIANCE -> GOVERNANCE separately)
  EXPECT_FALSE(bin::lowers_default_retention(lock_days(30, "COMPLIANCE"),
                                             lock_days(30, "GOVERNANCE")));
  // no default yet: anything
  EXPECT_FALSE(bin::lowers_default_retention(lock_no_rule(), lock_days(1)));
  EXPECT_FALSE(bin::lowers_default_retention(lock_no_rule(), lock_no_rule()));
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
  // no default retention: no cap here (client_retention_refused() refuses
  // clients in such a bucket)
  EXPECT_TRUE(bin::retention_within_default(lock_no_rule(),
                                            now + std::chrono::days(3650), now, skew));
}

TEST(ObjlockBin, LowerDefaultRetentionHugeYears)
{
  // compared as periods: no real_time overflow with absurd Years
  EXPECT_FALSE(bin::lowers_default_retention(lock_days(30), lock_years(2000000000)));
  EXPECT_TRUE(bin::lowers_default_retention(lock_years(2000000000), lock_years(100)));
  EXPECT_TRUE(bin::lowers_default_retention(lock_years(2000000000), lock_days(30)));
}

TEST(ObjlockBin, LockConfigClientRefusedOnceSet)
{
  // review 8071764549 #3: an owner key raising N to 100 years is a
  // permanent lock bomb, since N can never be lowered again
  const auto cur = lock_days(1, "COMPLIANCE");
  EXPECT_NE(nullptr, bin::lock_config_change_refused(cur, lock_years(100), false));
  EXPECT_NE(nullptr, bin::lock_config_change_refused(cur, lock_days(2, "COMPLIANCE"), false));
  // not even the same configuration again, nor a mode change
  EXPECT_NE(nullptr, bin::lock_config_change_refused(cur, lock_days(1, "COMPLIANCE"), false));
  EXPECT_NE(nullptr, bin::lock_config_change_refused(lock_days(1, "GOVERNANCE"),
                                                     lock_days(1, "COMPLIANCE"), false));
  EXPECT_NE(nullptr, bin::lock_config_change_refused(cur, lock_days(1, "GOVERNANCE"), false));
  EXPECT_NE(nullptr, bin::lock_config_change_refused(cur, lock_no_rule(), false));
  EXPECT_NE(nullptr, bin::lock_config_change_refused(cur, lock_days(1), false));
}

TEST(ObjlockBin, LockConfigFirstRuleOperatorOnly)
{
  // review 8076754919 #1: an owner key setting the first rule to 100 years
  // (or turning object lock on for its versioned bucket with Years=100) is
  // the same permanent lock bomb as raising it later
  EXPECT_NE(nullptr, bin::lock_config_change_refused(lock_no_rule(), lock_days(30), false));
  EXPECT_NE(nullptr, bin::lock_config_change_refused(lock_no_rule(), lock_days(36500), false));
  EXPECT_NE(nullptr, bin::lock_config_change_refused(lock_no_rule(), lock_years(100), false));
  EXPECT_NE(nullptr, bin::lock_config_change_refused(lock_no_rule(), lock_days(1), false));
  // not even enabling object lock without a rule
  EXPECT_NE(nullptr, bin::lock_config_change_refused(lock_no_rule(), lock_no_rule(), false));
  // the operator sets the first rule (up to the limits)
  EXPECT_EQ(nullptr, bin::lock_config_change_refused(lock_no_rule(), lock_days(30), true));
  EXPECT_EQ(nullptr, bin::lock_config_change_refused(lock_no_rule(), lock_days(36500), true));
  EXPECT_EQ(nullptr, bin::lock_config_change_refused(lock_no_rule(), lock_years(100), true));
  EXPECT_EQ(nullptr, bin::lock_config_change_refused(lock_no_rule(), lock_no_rule(), true));
}

TEST(ObjlockBin, ClientRetentionRefused)
{
  constexpr ceph::timespan skew = 15min;
  const auto l = lock_days(30, "COMPLIANCE");
  // within N (+ skew): allowed, as backup software sets it
  EXPECT_EQ(nullptr, bin::client_retention_refused(true, l, false, now + 1h, now, skew));
  EXPECT_EQ(nullptr, bin::client_retention_refused(true, l, false,
      now + std::chrono::days(30) + 10min, now, skew));
  // beyond N: refused
  EXPECT_NE(nullptr, bin::client_retention_refused(true, l, false,
      now + std::chrono::days(30) + 16min, now, skew));
  EXPECT_NE(nullptr, bin::client_retention_refused(true, l, false,
      now + std::chrono::days(365 * 200), now, skew));
  // review 8076754919 #1: a lock bucket without a default rule has no N to
  // cap by, so a client can't set any retention there (+200 years headers,
  // ?retention, multipart created before the rule)
  EXPECT_NE(nullptr, bin::client_retention_refused(true, lock_no_rule(), false,
      now + 1h, now, skew));
  EXPECT_NE(nullptr, bin::client_retention_refused(true, lock_no_rule(), false,
      now + std::chrono::days(365 * 200), now, skew));
  // the operator (review 8085640514 follow-up: a leaked operator key must
  // not plant lock bombs either): within N where there is a default rule,
  // within rgw_nk_objlock_max_days where there is none
  EXPECT_NE(nullptr, bin::client_retention_refused(true, lock_no_rule(), true,
      now + std::chrono::days(365 * 200), now, skew));
  EXPECT_NE(nullptr, bin::client_retention_refused(true, l, true,
      now + std::chrono::days(365 * 200), now, skew));
  EXPECT_NE(nullptr, bin::client_retention_refused(true, l, true,
      now + std::chrono::days(30) + 16min, now, skew, 3650));
  EXPECT_EQ(nullptr, bin::client_retention_refused(true, l, true,
      now + std::chrono::days(30), now, skew, 3650));
  EXPECT_EQ(nullptr, bin::client_retention_refused(true, lock_no_rule(), true,
      now + std::chrono::days(3650), now, skew, 3650));
  EXPECT_NE(nullptr, bin::client_retention_refused(true, lock_no_rule(), true,
      now + std::chrono::days(3651), now, skew, 3650));
  EXPECT_NE(nullptr, bin::client_retention_refused(true, lock_no_rule(), true,
      now + std::chrono::days(2), now, skew, 1));
  // buckets without object lock: S3 refuses lock headers there itself
  EXPECT_EQ(nullptr, bin::client_retention_refused(false, lock_no_rule(), false,
      now + std::chrono::days(365 * 200), now, skew));
}

TEST(ObjlockBin, CreateLockBucketOperatorOnly)
{
  EXPECT_NE(nullptr, bin::create_lock_bucket_refused(true, false));
  EXPECT_EQ(nullptr, bin::create_lock_bucket_refused(true, true));
  EXPECT_EQ(nullptr, bin::create_lock_bucket_refused(false, false));
  EXPECT_EQ(nullptr, bin::create_lock_bucket_refused(false, true));
}

TEST(ObjlockBin, AdminToolBypassOnlyWhenSet)
{
  // the radosgw daemon never calls set_admin_tool(); radosgw-admin does,
  // first thing in main(). This test binary is neither until it calls it.
  EXPECT_FALSE(bin::admin_tool());
  bin::set_admin_tool();
  EXPECT_TRUE(bin::admin_tool());
}

TEST(ObjlockBin, RemoveBypassGcRefusedForLockBuckets)
{
  // review 8079600644 #1: DELETE /admin/bucket?purge-objects&bypass-gc
  // deleted the RADOS objects of locked versions without asking the bin;
  // in the daemon (admin_tool false) it is refused before anything happens
  EXPECT_NE(nullptr, bin::remove_bypass_gc_refused(true, false));
  // radosgw-admin bucket rm --purge-objects --bypass-gc may
  EXPECT_EQ(nullptr, bin::remove_bypass_gc_refused(true, true));
  // buckets without object lock: as upstream
  EXPECT_EQ(nullptr, bin::remove_bypass_gc_refused(false, false));
  EXPECT_EQ(nullptr, bin::remove_bypass_gc_refused(false, true));
}

TEST(ObjlockBin, MetadataRestBucketTypesRefused)
{
  // review 8081802518 #1: PUT bucket.instance of a new key that shares a
  // lock bucket's bucket_id (lock flag dropped) made an unlocked alias of its
  // data. Default-deny: bucket and bucket.instance, every bucket, PUT and
  // DELETE, admin / caps / system keys alike
  EXPECT_NE(nullptr, bin::metadata_rest_change_refused("bucket", false));
  EXPECT_NE(nullptr, bin::metadata_rest_change_refused("bucket.instance", false));
  // every other type too (review 8083755687: DELETE user hid the owner's
  // lock bucket, PUT user / account with account_id re-owned it)
  for (auto t : {"user", "roles", "topic", "account", "group", "otp", "",
                 "bucket.instance2", "USER", "otp:x"}) {
    EXPECT_NE(nullptr, bin::metadata_rest_change_refused(t, false)) << t;
  }
  // radosgw-admin metadata put / rm: the cluster root's tool may
  for (auto t : {"bucket", "bucket.instance", "user", "account", "roles"}) {
    EXPECT_EQ(nullptr, bin::metadata_rest_change_refused(t, true)) << t;
  }
}

TEST(ObjlockBin, AdminRestAllowlist)
{
  auto refused = [](std::string_view res, std::string_view method,
                    bool index = false, bool multisite = false,
                    bool admin_tool = false) {
    bin::AdminRestView v;
    v.resource = res;
    v.method = method;
    v.bucket_index = index;
    v.multisite = multisite;
    return bin::admin_rest_refused(v, admin_tool) != nullptr;
  };
  // the reads, any zone
  for (auto r : {"info", "usage", "account", "ratelimit", "bucket"}) {
    EXPECT_FALSE(refused(r, "GET")) << r;
    EXPECT_FALSE(refused(r, "GET", false, true)) << r;
  }
  // review 8092888992 follow-up 1: user info carries the user's secret keys
  // (never); metadata too (multisite metadata sync only)
  EXPECT_TRUE(refused("user", "GET"));
  EXPECT_TRUE(refused("user", "GET", false, true));
  EXPECT_TRUE(refused("metadata", "GET"));
  EXPECT_FALSE(refused("metadata", "GET", false, true));
  EXPECT_FALSE(refused("user", "GET", false, false, true));
  EXPECT_FALSE(refused("metadata", "GET", false, false, true));
  // GET /admin/bucket?index (check, fix) is not a read
  EXPECT_TRUE(refused("bucket", "GET", true));
  EXPECT_TRUE(refused("bucket", "GET", true, true));
  // every change, every resource, single site and multisite
  for (auto r : {"info", "usage", "account", "ratelimit", "user", "bucket",
                 "metadata", "log", "config", "realm", "", "zone", "topic",
                 "notifications", "Bucket", "bucket/x", "user "}) {
    for (auto m : {"PUT", "POST", "DELETE", "HEAD", "COPY", "OPTIONS", "",
                   "get", "PATCH"}) {
      if (std::string_view(r) == "log" && std::string_view(m) == "POST") {
        continue; // multisite only, below
      }
      EXPECT_TRUE(refused(r, m)) << r << " " << m;
      EXPECT_TRUE(refused(r, m, false, true)) << r << " " << m;
    }
  }
  // unknown / future resources: refused even for GET
  for (auto r : {"", "zone", "topic", "notifications", "Bucket", "bucket/x",
                 "user ", "reshard", "sync"}) {
    EXPECT_TRUE(refused(r, "GET")) << r;
    EXPECT_TRUE(refused(r, "GET", false, true)) << r;
  }
  // multisite sync endpoints: refused unless the zone is multisite
  for (auto r : {"log", "config", "realm"}) {
    EXPECT_TRUE(refused(r, "GET")) << r;
    EXPECT_FALSE(refused(r, "GET", false, true)) << r;
  }
  EXPECT_TRUE(refused("log", "POST"));
  EXPECT_FALSE(refused("log", "POST", false, true));
  EXPECT_TRUE(refused("log", "DELETE", false, true));   // log trim
  EXPECT_TRUE(refused("realm", "POST", false, true));   // period push
  EXPECT_TRUE(refused("config", "POST", false, true));
  // radosgw-admin doesn't serve REST, but the decision is the same as
  // everywhere: the cluster root's tool is never refused
  EXPECT_FALSE(refused("bucket", "PUT", false, false, true));
  EXPECT_FALSE(refused("metadata", "DELETE", false, false, true));
}

TEST(ObjlockBin, BucketChownRefused)
{
  // review 8083755687 #2: /admin/user account-id -> adopt_user_buckets()
  // -> chown() moved a lock bucket to an attacker's account
  EXPECT_NE(nullptr, bin::bucket_chown_refused(true, false));
  EXPECT_EQ(nullptr, bin::bucket_chown_refused(false, false));
  EXPECT_EQ(nullptr, bin::bucket_chown_refused(true, true));
  EXPECT_EQ(nullptr, bin::bucket_chown_refused(false, true));
}

TEST(ObjlockBin, BucketLinkRefused)
{
  using LV = bin::LinkView;
  auto lv = [](bool lock, bool cur, bool rename, bool texists, bool tsame) {
    LV v;
    v.source_lock = lock;
    v.source_is_current = cur;
    v.name_changes = rename;
    v.target_exists = texists;
    v.target_same_id = tsame;
    return v;
  };
  // plain bucket, change owner only (target = its own entry point): allowed
  EXPECT_EQ(nullptr, bin::bucket_link_refused(lv(false, true, false, true, true), false));
  // plain bucket renamed to a free name: allowed
  EXPECT_EQ(nullptr, bin::bucket_link_refused(lv(false, true, true, false, false), false));
  // review 8081802518 #2: renaming onto an existing name (a lock bucket's)
  EXPECT_NE(nullptr, bin::bucket_link_refused(lv(false, true, true, true, false), false));
  // bucket-id of another instance (stale / pre-reshard / orphan alias)
  // re-pointing a name: refused, also when the name is free
  EXPECT_NE(nullptr, bin::bucket_link_refused(lv(false, false, false, true, false), false));
  EXPECT_NE(nullptr, bin::bucket_link_refused(lv(false, false, true, false, false), false));
  // same name, entry point points elsewhere
  EXPECT_NE(nullptr, bin::bucket_link_refused(lv(false, true, false, true, false), false));
  // lock buckets: never linked, not even a change of owner
  EXPECT_NE(nullptr, bin::bucket_link_refused(lv(true, true, false, true, true), false));
  EXPECT_NE(nullptr, bin::bucket_link_refused(lv(true, true, true, false, false), false));
  // radosgw-admin bucket link: the cluster root's tool may
  EXPECT_EQ(nullptr, bin::bucket_link_refused(lv(true, false, true, true, false), true));
}

TEST(ObjlockBin, BucketUnlinkIndexFixPeriodRefused)
{
  EXPECT_NE(nullptr, bin::bucket_unlink_refused(true, false));
  EXPECT_EQ(nullptr, bin::bucket_unlink_refused(true, true));
  EXPECT_EQ(nullptr, bin::bucket_unlink_refused(false, false));

  EXPECT_NE(nullptr, bin::lock_bucket_index_fix_refused(true, true, false));
  EXPECT_EQ(nullptr, bin::lock_bucket_index_fix_refused(true, false, false));
  EXPECT_EQ(nullptr, bin::lock_bucket_index_fix_refused(false, true, false));
  EXPECT_EQ(nullptr, bin::lock_bucket_index_fix_refused(true, true, true));

  EXPECT_NE(nullptr, bin::period_post_refused(false));
  EXPECT_EQ(nullptr, bin::period_post_refused(true));
}

TEST(ObjlockBin, SysBucketInstanceOnlyForReads)
{
  // rgwx-bucket-instance (system requests): reads only
  EXPECT_EQ(nullptr, bin::sys_bucket_instance_refused(false, false, false));
  EXPECT_EQ(nullptr, bin::sys_bucket_instance_refused(true, true, false));
  EXPECT_NE(nullptr, bin::sys_bucket_instance_refused(true, false, false));
  EXPECT_EQ(nullptr, bin::sys_bucket_instance_refused(true, false, true));
}

TEST(ObjlockBin, LockConfigSystemMayOnlyRaise)
{
  const auto cur = lock_days(30, "COMPLIANCE");
  EXPECT_EQ(nullptr, bin::lock_config_change_refused(cur, lock_days(31, "COMPLIANCE"), true));
  EXPECT_EQ(nullptr, bin::lock_config_change_refused(cur, lock_years(1), true));
  EXPECT_EQ(nullptr, bin::lock_config_change_refused(cur, lock_days(30, "COMPLIANCE"), true));
  // owner 8068936644: nobody lowers it, NK's system user included
  EXPECT_NE(nullptr, bin::lock_config_change_refused(cur, lock_days(29, "COMPLIANCE"), true));
  EXPECT_NE(nullptr, bin::lock_config_change_refused(lock_years(100), lock_days(1, "COMPLIANCE"), true));
  EXPECT_NE(nullptr, bin::lock_config_change_refused(cur, lock_no_rule(), true));
  // COMPLIANCE -> GOVERNANCE is a weakening, even with a longer period
  EXPECT_NE(nullptr, bin::lock_config_change_refused(cur, lock_days(60, "GOVERNANCE"), true));
  EXPECT_NE(nullptr, bin::lock_config_change_refused(lock_years(1), lock_years(2, "GOVERNANCE"), true));
  // GOVERNANCE -> COMPLIANCE is a strengthening
  EXPECT_EQ(nullptr, bin::lock_config_change_refused(lock_days(30, "GOVERNANCE"),
                                                     lock_days(30, "COMPLIANCE"), true));
  EXPECT_EQ(nullptr, bin::lock_config_change_refused(lock_days(30, "GOVERNANCE"),
                                                     lock_days(40, "GOVERNANCE"), true));
}

TEST(ObjlockBin, SameInstance)
{
  EXPECT_TRUE(bin::same_instance("", "null"));
  EXPECT_TRUE(bin::same_instance("null", ""));
  EXPECT_TRUE(bin::same_instance("abc", "abc"));
  EXPECT_FALSE(bin::same_instance("abc", ""));
  EXPECT_FALSE(bin::same_instance("null", "abc"));
}

TEST(ObjlockBin, AlreadyExtendedNullVersion)
{
  // review 8071764549 #1: "" used to mean "nothing extended", and the null
  // version normalises to "" too, so the sweep skipped a displaced null
  EXPECT_FALSE(bin::already_extended(std::nullopt, ""));
  EXPECT_FALSE(bin::already_extended(std::nullopt, "null"));
  EXPECT_FALSE(bin::already_extended(std::nullopt, "abc"));
  EXPECT_TRUE(bin::already_extended(std::string(""), "null"));
  EXPECT_TRUE(bin::already_extended(std::string("null"), ""));
  EXPECT_FALSE(bin::already_extended(std::string("abc"), ""));
  EXPECT_TRUE(bin::already_extended(std::string("abc"), "abc"));
}

TEST(ObjlockBin, HeadHoldsCurrent)
{
  bin::OlhView null_current{true, false, ""};
  bin::OlhView null_current2{true, false, "null"};
  bin::OlhView dm_current{true, true, "dm1"};
  bin::OlhView null_dm{true, true, ""};
  bin::OlhView other_current{true, false, "v2"};
  bin::OlhView gone{false, false, ""};
  // plain head, never versioned: the current (null) version
  EXPECT_TRUE(bin::head_holds_current(true, false, true, nullptr));
  EXPECT_TRUE(bin::head_holds_current(true, false, false, nullptr));
  EXPECT_FALSE(bin::head_holds_current(false, false, true, nullptr));
  // review #1: null version in the OLH head (suspended, then enabled)
  EXPECT_TRUE(bin::head_holds_current(true, true, true, &null_current));
  EXPECT_TRUE(bin::head_holds_current(true, true, true, &null_current2));
  // OLH head without data: delete marker / pointer only
  EXPECT_FALSE(bin::head_holds_current(true, true, false, &null_current));
  EXPECT_FALSE(bin::head_holds_current(true, true, false, nullptr));
  // null data in the head but a delete marker (or another version) on top
  EXPECT_FALSE(bin::head_holds_current(true, true, true, &dm_current));
  EXPECT_FALSE(bin::head_holds_current(true, true, true, &null_dm));
  EXPECT_FALSE(bin::head_holds_current(true, true, true, &other_current));
  EXPECT_FALSE(bin::head_holds_current(true, true, true, &gone));
  // data without an OLH entry: treated as current (locks, never loses)
  EXPECT_TRUE(bin::head_holds_current(true, true, true, nullptr));
}

TEST(ObjlockBin, VersionCurrencyNull)
{
  // review 8071764549 #2: the null version's bucket index entry, read by
  // its plain key, is the version marker (no FLAG_VER) and looks current
  bin::OlhView v2_current{true, false, "v2"};
  auto c = bin::version_currency("", &v2_current, true, false);
  EXPECT_FALSE(c.current);
  EXPECT_FALSE(c.delete_marker);
  bin::OlhView dm_current{true, true, "dm1"};
  c = bin::version_currency("", &dm_current, true, false);
  EXPECT_FALSE(c.current);
  // the null version is current
  bin::OlhView null_current{true, false, ""};
  c = bin::version_currency("", &null_current, true, false);
  EXPECT_TRUE(c.current);
  EXPECT_FALSE(c.delete_marker);
  bin::OlhView null_current2{true, false, "null"};
  EXPECT_TRUE(bin::version_currency("", &null_current2, false, false).current);
  // the current null version is a delete marker (suspended DELETE)
  bin::OlhView null_dm{true, true, ""};
  c = bin::version_currency("", &null_dm, true, false);
  EXPECT_TRUE(c.current);
  EXPECT_TRUE(c.delete_marker);
  // no OLH entry: a plain, never versioned key; the entry decides
  c = bin::version_currency("", nullptr, true, false);
  EXPECT_TRUE(c.current);
  EXPECT_FALSE(c.delete_marker);
}

TEST(ObjlockBin, VersionCurrencyInstances)
{
  bin::OlhView v2_current{true, false, "v2"};
  EXPECT_TRUE(bin::version_currency("v2", &v2_current, false, false).current);
  EXPECT_FALSE(bin::version_currency("v1", &v2_current, true, false).current);
  bin::OlhView dm_current{true, true, "dm1"};
  auto c = bin::version_currency("dm1", &dm_current, false, false);
  EXPECT_TRUE(c.current);
  EXPECT_TRUE(c.delete_marker);
  EXPECT_FALSE(bin::version_currency("v2", &dm_current, true, false).current);
  bin::OlhView gone{false, false, "v2"};
  EXPECT_FALSE(bin::version_currency("v2", &gone, true, false).current);
}

static const ceph::real_time max_time =
    ceph::real_time(ceph::timespan(std::numeric_limits<uint64_t>::max()));

TEST(ObjlockBin, DefaultRetentionLimits)
{
  EXPECT_FALSE(bin::default_retention_too_long(lock_no_rule()));
  EXPECT_FALSE(bin::default_retention_too_long(lock_days(1)));
  EXPECT_FALSE(bin::default_retention_too_long(lock_days(36500)));
  EXPECT_TRUE(bin::default_retention_too_long(lock_days(36501)));
  EXPECT_TRUE(bin::default_retention_too_long(lock_days(213504)));
  EXPECT_TRUE(bin::default_retention_too_long(lock_days(250000)));
  EXPECT_FALSE(bin::default_retention_too_long(lock_years(100)));
  EXPECT_TRUE(bin::default_retention_too_long(lock_years(101)));
  EXPECT_TRUE(bin::default_retention_too_long(lock_years(600)));
}

TEST(ObjlockBin, LockConfigTooLongRefusedForEveryone)
{
  // the first rule of a bucket, by the owner and by the operator
  EXPECT_NE(nullptr, bin::lock_config_change_refused(
      lock_no_rule(), lock_days(250000), false));
  EXPECT_NE(nullptr, bin::lock_config_change_refused(
      lock_no_rule(), lock_years(600), true));
  EXPECT_EQ(nullptr, bin::lock_config_change_refused(
      lock_no_rule(), lock_days(36500), true));
  // the operator raising past the limit (213504 days wrapped to 25 minutes)
  EXPECT_NE(nullptr, bin::lock_config_change_refused(
      lock_days(1, "COMPLIANCE"), lock_days(213504, "COMPLIANCE"), true));
  EXPECT_NE(nullptr, bin::lock_config_change_refused(
      lock_days(1, "COMPLIANCE"), lock_years(101), true));
  EXPECT_EQ(nullptr, bin::lock_config_change_refused(
      lock_days(1, "COMPLIANCE"), lock_days(36500, "COMPLIANCE"), true));
  EXPECT_EQ(nullptr, bin::lock_config_change_refused(
      lock_days(1, "COMPLIANCE"), lock_years(100), true));
}

TEST(ObjlockBin, DefaultUntilMatchesStockInRange)
{
  for (int d : {1, 30, 365, 36500}) {
    auto l = lock_days(d);
    EXPECT_EQ(l.get_lock_until_date(now), bin::default_until(l, now)) << d;
  }
  for (int y : {1, 7, 100}) {
    auto l = lock_years(y);
    EXPECT_EQ(l.get_lock_until_date(now), bin::default_until(l, now)) << y;
  }
  EXPECT_EQ(ceph::real_time(), bin::default_until(lock_no_rule(), now));
}

TEST(ObjlockBin, DefaultUntilSaturatesInsteadOfWrapping)
{
  // a rule longer than the limits, written before they existed: the stock
  // date wraps around (213504 days ends about 25 minutes from now)
  for (auto l : {lock_days(213504), lock_days(250000), lock_years(600),
                 lock_years(1000000)}) {
    const auto until = bin::default_until(l, now);
    EXPECT_GT(until, now + std::chrono::days(36500));
    EXPECT_EQ(max_time, until);
    auto r = bin::retention_when_noncurrent(l, nullptr, now, slack);
    ASSERT_TRUE(r);
    EXPECT_EQ(max_time, r->get_retain_until_date());
    // a client date up to it is allowed, and the slack doesn't wrap either
    EXPECT_TRUE(bin::retention_within_default(l, now + std::chrono::days(36500),
                                              now, slack));
  }
}

TEST(ObjlockBin, NoncurrentSlackDoesNotWrap)
{
  // an existing lock at the largest date: + slack must not wrap to 1970
  RGWObjectRetention at_max("COMPLIANCE", max_time);
  EXPECT_FALSE(bin::retention_when_noncurrent(lock_years(100), &at_max, now, slack));
  EXPECT_FALSE(bin::retention_when_noncurrent(lock_days(250000), &at_max, now, slack));
}

TEST(ObjlockBin, ComplianceLocked)
{
  EXPECT_FALSE(bin::compliance_locked(nullptr, now));
  RGWObjectRetention c_future("COMPLIANCE", now + 1h);
  RGWObjectRetention c_past("COMPLIANCE", now - 1h);
  RGWObjectRetention g_future("GOVERNANCE", now + 1h);
  EXPECT_TRUE(bin::compliance_locked(&c_future, now));
  EXPECT_FALSE(bin::compliance_locked(&c_past, now));
  // GOVERNANCE may be bypassed; that is checked in rgw_op
  EXPECT_FALSE(bin::compliance_locked(&g_future, now));
}

TEST(ObjlockBin, ExpiryBlocked)
{
  EXPECT_FALSE(bin::expiry_blocked(nullptr, nullptr, now));
  RGWObjectRetention c_future("COMPLIANCE", now + 1h);
  RGWObjectRetention c_past("COMPLIANCE", now - 1h);
  RGWObjectRetention g_future("GOVERNANCE", now + 1h);
  EXPECT_TRUE(bin::expiry_blocked(&c_future, nullptr, now));
  EXPECT_TRUE(bin::expiry_blocked(&g_future, nullptr, now));
  EXPECT_FALSE(bin::expiry_blocked(&c_past, nullptr, now));
  RGWObjectLegalHold on("ON"), off("OFF");
  EXPECT_TRUE(bin::expiry_blocked(nullptr, &on, now));
  EXPECT_TRUE(bin::expiry_blocked(&c_past, &on, now));
  EXPECT_FALSE(bin::expiry_blocked(nullptr, &off, now));
}

// review 8085640514 follow-up: raising N is capped by the cluster setting
// rgw_nk_objlock_max_days (default 3650), for the operator as well
TEST(ObjlockBin, OperatorRaiseCappedByClusterSetting)
{
  constexpr int cap = 3650;
  EXPECT_EQ(nullptr, bin::lock_config_change_refused(lock_no_rule(),
      lock_days(3650, "COMPLIANCE"), true, cap));
  EXPECT_NE(nullptr, bin::lock_config_change_refused(lock_no_rule(),
      lock_days(3651, "COMPLIANCE"), true, cap));
  EXPECT_EQ(nullptr, bin::lock_config_change_refused(lock_no_rule(),
      lock_years(10), true, cap));
  EXPECT_NE(nullptr, bin::lock_config_change_refused(lock_no_rule(),
      lock_years(11), true, cap));
  EXPECT_NE(nullptr, bin::lock_config_change_refused(lock_no_rule(),
      lock_years(100), true, cap));
  const auto cur = lock_days(30, "COMPLIANCE");
  EXPECT_EQ(nullptr, bin::lock_config_change_refused(cur,
      lock_days(365, "COMPLIANCE"), true, cap));
  EXPECT_NE(nullptr, bin::lock_config_change_refused(cur,
      lock_days(36500, "COMPLIANCE"), true, cap));
  EXPECT_NE(nullptr, bin::lock_config_change_refused(cur, lock_years(100),
      true, cap));
  // a smaller cap set by the cluster root
  EXPECT_NE(nullptr, bin::lock_config_change_refused(cur,
      lock_days(31, "COMPLIANCE"), true, 30));
  // a rule set before the cap (or before a lower cap) is kept: the same
  // rule again is accepted, any change must still not lower it and is
  // above the cap, so refused
  const auto old = lock_days(5000, "COMPLIANCE");
  EXPECT_EQ(nullptr, bin::lock_config_change_refused(old,
      lock_days(5000, "COMPLIANCE"), true, cap));
  EXPECT_NE(nullptr, bin::lock_config_change_refused(old,
      lock_days(5001, "COMPLIANCE"), true, cap));
  EXPECT_NE(nullptr, bin::lock_config_change_refused(old,
      lock_days(30, "COMPLIANCE"), true, cap));
  // clients: still never
  EXPECT_NE(nullptr, bin::lock_config_change_refused(cur,
      lock_days(31, "COMPLIANCE"), false, cap));
  EXPECT_FALSE(bin::default_retention_exceeds(lock_no_rule(), 1));
  EXPECT_TRUE(bin::default_retention_exceeds(lock_years(1), 364));
  EXPECT_FALSE(bin::default_retention_exceeds(lock_years(1), 365));
}

static bin::SysRequestView sysreq(bool lock, bool read_only, RGWOpType t,
                                  bool multisite,
                                  std::vector<std::string> params = {},
                                  bool owner = true)
{
  bin::SysRequestView v;
  v.lock_bucket = lock;
  v.read_only = read_only;
  v.op_type = t;
  v.multisite = multisite;
  v.params = std::move(params);
  v.acts_as_owner = owner;
  return v;
}

// review 8085640514: rgwx-* parameters of system requests are an allowlist
TEST(ObjlockBin, SysRequestParamsAllowlist)
{
  std::string p;
  // rgwx-uid: always
  EXPECT_EQ(nullptr, bin::sys_request_refused(
      sysreq(true, false, RGW_OP_PUT_LC, false, {"rgwx-uid"}), false));
  EXPECT_EQ(nullptr, bin::sys_request_refused(
      sysreq(false, false, RGW_OP_PUT_OBJ, false, {"rgwx-uid"}), false));
  // single site: nothing else, any bucket, any method
  for (const char* name : {"rgwx-version-id", "rgwx-versioned-epoch",
                           "rgwx-source-zone", "rgwx-copy-if-newer",
                           "rgwx-zonegroup", "rgwx-bucket-instance",
                           "rgwx-perm-check-uid", "rgwx-prepend-metadata",
                           "rgwx-stat", "rgwx-sync-manifest",
                           "rgwx-skip-decrypt", "rgwx-no-precondition-error",
                           "rgwx-something-new"}) {
    for (bool lock : {true, false}) {
      for (bool ro : {true, false}) {
        p.clear();
        EXPECT_NE(nullptr, bin::sys_request_refused(
            sysreq(lock, ro, ro ? RGW_OP_GET_OBJ : RGW_OP_PUT_OBJ, false,
                   {"rgwx-uid", name}), false, &p)) << name;
        EXPECT_EQ(name, p);
      }
    }
  }
  // the reviewer's four write paths, on a single site lock bucket
  for (auto t : {RGW_OP_PUT_OBJ, RGW_OP_COPY_OBJ,
                 RGW_OP_COMPLETE_MULTIPART, RGW_OP_DELETE_OBJ}) {
    EXPECT_NE(nullptr, bin::sys_request_refused(
        sysreq(true, false, t, false, {"rgwx-version-id"}), false));
    EXPECT_NE(nullptr, bin::sys_request_refused(
        sysreq(true, false, t, false, {"rgwx-version-id",
                                       "rgwx-versioned-epoch"}), false));
  }
  // multisite, bucket without object lock: as upstream
  EXPECT_EQ(nullptr, bin::sys_request_refused(
      sysreq(false, false, RGW_OP_PUT_OBJ, true,
             {"rgwx-version-id", "rgwx-versioned-epoch"}), false));
  // multisite, object lock bucket: zonegroup; read-side sync params on reads
  EXPECT_EQ(nullptr, bin::sys_request_refused(
      sysreq(true, true, RGW_OP_GET_OBJ, true,
             {"rgwx-uid", "rgwx-perm-check-uid", "rgwx-prepend-metadata",
              "rgwx-stat", "rgwx-sync-manifest", "rgwx-sync-cloudtiered",
              "rgwx-skip-decrypt", "rgwx-if-not-replicated-to",
              "rgwx-bucket-instance", "rgwx-zonegroup"}), false));
  EXPECT_EQ(nullptr, bin::sys_request_refused(
      sysreq(true, false, RGW_OP_PUT_LC, true, {"rgwx-zonegroup"}), false));
  EXPECT_NE(nullptr, bin::sys_request_refused(
      sysreq(true, false, RGW_OP_PUT_LC, true, {"rgwx-stat"}), false));
  for (const char* name : {"rgwx-version-id", "rgwx-versioned-epoch",
                           "rgwx-source-zone", "rgwx-copy-if-newer",
                           "rgwx-no-precondition-error", "rgwx-new"}) {
    EXPECT_NE(nullptr, bin::sys_request_refused(
        sysreq(true, false, RGW_OP_PUT_OBJ, true, {name}), false)) << name;
    EXPECT_NE(nullptr, bin::sys_request_refused(
        sysreq(true, true, RGW_OP_GET_OBJ, true, {name}), false)) << name;
  }
  // radosgw-admin never goes through here
  EXPECT_EQ(nullptr, bin::sys_request_refused(
      sysreq(true, false, RGW_OP_PUT_OBJ, false, {"rgwx-version-id"}), true));
}

// review 8085640514 follow-up: what a system request may do to an object
// lock bucket is an allowlist (reads and NK's operator settings)
TEST(ObjlockBin, SysRequestOpsOnLockBucket)
{
  // reads
  for (auto t : {RGW_OP_GET_OBJ, RGW_OP_LIST_BUCKET, RGW_OP_STAT_BUCKET,
                 RGW_OP_GET_BUCKET_OBJ_LOCK, RGW_OP_GET_LC,
                 RGW_OP_GET_OBJ_RETENTION, RGW_OP_UNKNOWN}) {
    EXPECT_EQ(nullptr, bin::sys_request_refused(
        sysreq(true, true, t, false, {"rgwx-uid"}), false));
  }
  // the operator's settings (in the owner's name, see
  // SysRequestLockBucketOwnerOnly)
  for (auto t : {RGW_OP_PUT_BUCKET_OBJ_LOCK, RGW_OP_PUT_LC,
                 RGW_OP_PUT_OBJ_RETENTION, RGW_OP_DELETE_BUCKET}) {
    EXPECT_EQ(nullptr, bin::sys_request_refused(
        sysreq(true, false, t, false, {"rgwx-uid"}), false));
  }
  // review 8105949267: removing the lifecycle configuration is not one of
  // them, not even in the owner's name
  EXPECT_NE(nullptr, bin::sys_request_refused(
      sysreq(true, false, RGW_OP_DELETE_LC, false, {"rgwx-uid"}), false));
  EXPECT_NE(nullptr, bin::sys_request_refused(
      sysreq(true, false, RGW_OP_DELETE_LC, true, {"rgwx-uid"}), false));
  // buckets without object lock: as upstream
  EXPECT_EQ(nullptr, bin::sys_request_refused(
      sysreq(false, false, RGW_OP_DELETE_LC, false, {"rgwx-uid"}, false),
      false));
  // everything else, even without any rgwx-* parameter
  for (auto t : {RGW_OP_PUT_OBJ, RGW_OP_POST_OBJ, RGW_OP_COPY_OBJ,
                 RGW_OP_INIT_MULTIPART, RGW_OP_COMPLETE_MULTIPART,
                 RGW_OP_ABORT_MULTIPART, RGW_OP_DELETE_OBJ,
                 RGW_OP_DELETE_MULTI_OBJ, RGW_OP_PUT_ACLS,
                 RGW_OP_PUT_BUCKET_POLICY, RGW_OP_DELETE_BUCKET_POLICY,
                 RGW_OP_PUT_OBJ_TAGGING, RGW_OP_DELETE_OBJ_TAGGING,
                 RGW_OP_PUT_OBJ_LEGAL_HOLD, RGW_OP_SET_BUCKET_VERSIONING,
                 RGW_OP_CREATE_BUCKET, RGW_OP_PUT_BUCKET_REPLICATION,
                 RGW_OP_PUT_METADATA_OBJECT, RGW_OP_RESTORE_OBJ,
                 RGW_OP_UNKNOWN}) {
    EXPECT_NE(nullptr, bin::sys_request_refused(
        sysreq(true, false, t, false), false)) << t;
    EXPECT_NE(nullptr, bin::sys_request_refused(
        sysreq(true, false, t, true), false)) << t;
  }
  // buckets without object lock (and new buckets: CreateBucket): unchanged
  for (auto t : {RGW_OP_PUT_OBJ, RGW_OP_DELETE_OBJ, RGW_OP_CREATE_BUCKET,
                 RGW_OP_PUT_BUCKET_OBJ_LOCK}) {
    EXPECT_EQ(nullptr, bin::sys_request_refused(
        sysreq(false, false, t, false, {"rgwx-uid"}), false));
  }
  EXPECT_EQ(nullptr, bin::sys_request_refused(
      sysreq(true, false, RGW_OP_PUT_OBJ, false), true));
}

/* NK's keep rule: enabled, whole bucket, NoncurrentVersionExpiration */
static bin::LcRuleView bin_rule(int days)
{
  bin::LcRuleView v;
  v.enabled = true;
  v.whole_bucket = true;
  v.noncurrent_days = days;
  return v;
}

TEST(ObjlockBin, LockLifecycleOnlyCleansTheBin)
{
  const auto keep = bin_rule(30);
  bin::LcRuleView other; // delete markers, mpu, a prefix of noncurrent
  EXPECT_EQ(nullptr, bin::lock_lifecycle_refused({keep}, 3650, false));
  EXPECT_EQ(nullptr, bin::lock_lifecycle_refused({other, keep, other}, 3650,
                                                 false));
  bin::LcRuleView cur = keep;
  cur.current_expiration = true;
  EXPECT_NE(nullptr, bin::lock_lifecycle_refused({keep, cur}, 3650, false));
  EXPECT_NE(nullptr, bin::lock_lifecycle_refused({cur}, 3650, false));
  bin::LcRuleView tr = keep;
  tr.transition = true;
  EXPECT_NE(nullptr, bin::lock_lifecycle_refused({keep, tr}, 3650, false));
  EXPECT_EQ(nullptr, bin::lock_lifecycle_refused({cur, tr}, 3650, true));
}

// review 8105949267: the rule that empties the bin can't be removed, not by
// DELETE and not by a PUT that drops, disables, narrows or stretches it
TEST(ObjlockBin, LockLifecycleKeepsTheBinRule)
{
  bin::LcRuleView other; // ExpiredObjectDeleteMarker / AbortIncomplete...
  EXPECT_NE(nullptr, bin::lock_lifecycle_refused({}, 3650, false));
  EXPECT_NE(nullptr, bin::lock_lifecycle_refused({other}, 3650, false));
  auto off = bin_rule(30);
  off.enabled = false;
  EXPECT_NE(nullptr, bin::lock_lifecycle_refused({off}, 3650, false));
  auto prefix = bin_rule(30);
  prefix.whole_bucket = false;
  EXPECT_NE(nullptr, bin::lock_lifecycle_refused({prefix}, 3650, false));
  auto newer = bin_rule(30);
  newer.newer_noncurrent = true;
  EXPECT_NE(nullptr, bin::lock_lifecycle_refused({newer}, 3650, false));
  EXPECT_NE(nullptr, bin::lock_lifecycle_refused({bin_rule(0)}, 3650, false));
  EXPECT_NE(nullptr, bin::lock_lifecycle_refused({bin_rule(-1)}, 3650, false));
  // within the cluster's cap of N
  EXPECT_EQ(nullptr, bin::lock_lifecycle_refused({bin_rule(1)}, 3650, false));
  EXPECT_EQ(nullptr, bin::lock_lifecycle_refused({bin_rule(3650)}, 3650,
                                                 false));
  EXPECT_NE(nullptr, bin::lock_lifecycle_refused({bin_rule(3651)}, 3650,
                                                 false));
  EXPECT_NE(nullptr, bin::lock_lifecycle_refused({bin_rule(36500)}, 3650,
                                                 false));
  EXPECT_EQ(nullptr, bin::lock_lifecycle_refused({bin_rule(36500)}, 36500,
                                                 false));
  // one good rule is enough next to the others
  EXPECT_EQ(nullptr, bin::lock_lifecycle_refused({off, prefix, bin_rule(7)},
                                                 3650, false));
  // radosgw-admin
  EXPECT_EQ(nullptr, bin::lock_lifecycle_refused({}, 3650, true));
  EXPECT_EQ(nullptr, bin::lock_lifecycle_refused({off}, 3650, true));

  // DeleteBucketLifecycle: refused for every key below the cluster root
  EXPECT_NE(nullptr, bin::lock_lifecycle_delete_refused(true, false));
  EXPECT_EQ(nullptr, bin::lock_lifecycle_delete_refused(false, false));
  EXPECT_EQ(nullptr, bin::lock_lifecycle_delete_refused(true, true));
}

// review 8105949267: a system request changes an object lock bucket only in
// the name of its owner (rgwx-uid = the bucket's owner)
TEST(ObjlockBin, SysRequestLockBucketOwnerOnly)
{
  for (auto t : {RGW_OP_PUT_BUCKET_OBJ_LOCK, RGW_OP_PUT_LC,
                 RGW_OP_PUT_OBJ_RETENTION, RGW_OP_DELETE_BUCKET}) {
    for (bool multisite : {false, true}) {
      // rgwx-uid names the owner
      EXPECT_EQ(nullptr, bin::sys_request_refused(
          sysreq(true, false, t, multisite, {"rgwx-uid"}, true), false)) << t;
      // rgwx-uid names someone else
      EXPECT_NE(nullptr, bin::sys_request_refused(
          sysreq(true, false, t, multisite, {"rgwx-uid"}, false), false))
          << t;
      // no rgwx-uid: the system user acts as itself
      EXPECT_NE(nullptr, bin::sys_request_refused(
          sysreq(true, false, t, multisite, {}, false), false)) << t;
      // radosgw-admin
      EXPECT_EQ(nullptr, bin::sys_request_refused(
          sysreq(true, false, t, multisite, {}, false), true)) << t;
    }
    // buckets without object lock (or new ones): unchanged
    EXPECT_EQ(nullptr, bin::sys_request_refused(
        sysreq(false, false, t, false, {"rgwx-uid"}, false), false)) << t;
    EXPECT_EQ(nullptr, bin::sys_request_refused(
        sysreq(false, false, t, false, {}, false), false)) << t;
  }
  // reads of an object lock bucket: anyone's name
  for (auto t : {RGW_OP_GET_OBJ, RGW_OP_LIST_BUCKET, RGW_OP_GET_LC,
                 RGW_OP_GET_BUCKET_OBJ_LOCK}) {
    EXPECT_EQ(nullptr, bin::sys_request_refused(
        sysreq(true, true, t, false, {"rgwx-uid"}, false), false)) << t;
    EXPECT_EQ(nullptr, bin::sys_request_refused(
        sysreq(true, true, t, false, {}, false), false)) << t;
  }
  // CreateBucket of a new bucket (not a lock bucket yet): unchanged
  EXPECT_EQ(nullptr, bin::sys_request_refused(
      sysreq(false, false, RGW_OP_CREATE_BUCKET, false, {"rgwx-uid"}, false),
      false));
  // the other refusals win over the owner check
  EXPECT_NE(nullptr, bin::sys_request_refused(
      sysreq(true, false, RGW_OP_PUT_OBJ, false, {"rgwx-uid"}, true), false));
  EXPECT_NE(nullptr, bin::sys_request_refused(
      sysreq(true, false, RGW_OP_PUT_LC, false,
             {"rgwx-uid", "rgwx-version-id"}, true), false));
}

// review 8085640514 #2: the RADOS layer never writes an existing version of
// an object lock bucket again
TEST(ObjlockBin, VersionRewriteRefused)
{
  bin::VersionWriteView v;
  v.lock_enabled = true;
  v.bin_active = true;
  v.instance = "v0";
  v.exists = true;
  v.locked = true;
  EXPECT_NE(nullptr, bin::version_rewrite_refused(v, false));
  // the daemon's own transition / restore, radosgw-admin
  v.inprocess_rewrite = true;
  EXPECT_EQ(nullptr, bin::version_rewrite_refused(v, false));
  v.inprocess_rewrite = false;
  EXPECT_EQ(nullptr, bin::version_rewrite_refused(v, true));
  // a bin bucket: also when the lock ran out (the current version is
  // rewritten in place without going through the bin)
  v.locked = false;
  EXPECT_NE(nullptr, bin::version_rewrite_refused(v, false));
  // a lock bucket without a default rule: only locked versions
  v.bin_active = false;
  EXPECT_EQ(nullptr, bin::version_rewrite_refused(v, false));
  v.locked = true;
  EXPECT_NE(nullptr, bin::version_rewrite_refused(v, false));
  // a new version id
  v.exists = false;
  v.bin_active = true;
  EXPECT_EQ(nullptr, bin::version_rewrite_refused(v, false));
  // explicit null version
  v.instance = "null";
  EXPECT_NE(nullptr, bin::version_rewrite_refused(v, false));
  // the null version written by the daemon (versioning suspended): no instance
  v.instance = "";
  v.exists = true;
  EXPECT_EQ(nullptr, bin::version_rewrite_refused(v, false));
  // buckets without object lock: as upstream
  v.lock_enabled = false;
  v.instance = "v0";
  EXPECT_EQ(nullptr, bin::version_rewrite_refused(v, false));

  RGWObjectRetention g_future("GOVERNANCE", now + 1h);
  RGWObjectRetention c_past("COMPLIANCE", now - 1h);
  RGWObjectLegalHold on("ON");
  EXPECT_TRUE(bin::version_locked(&g_future, nullptr, now));
  EXPECT_FALSE(bin::version_locked(&c_past, nullptr, now));
  EXPECT_TRUE(bin::version_locked(&c_past, &on, now));
  EXPECT_FALSE(bin::version_locked(nullptr, nullptr, now));
}

TEST(ObjlockBin, MarkerVersionRefused)
{
  EXPECT_EQ(nullptr, bin::marker_version_refused(true, "", true, false));
  EXPECT_EQ(nullptr, bin::marker_version_refused(true, "newid", false, false));
  EXPECT_NE(nullptr, bin::marker_version_refused(true, "v1", true, false));
  EXPECT_NE(nullptr, bin::marker_version_refused(true, "null", false, false));
  EXPECT_EQ(nullptr, bin::marker_version_refused(true, "v1", true, true));
  EXPECT_EQ(nullptr, bin::marker_version_refused(false, "v1", true, false));
}

// review 8089779704 follow-ups 2 and 3: object lock is only turned on when a
// bucket is created; never for an existing bucket, system requests included
TEST(ObjlockBin, EnableLockOnlyAtCreate)
{
  EXPECT_NE(nullptr, bin::enable_lock_refused(false, false));
  // a lock bucket keeps its rule changes to lock_config_change_refused()
  EXPECT_EQ(nullptr, bin::enable_lock_refused(true, false));
  // radosgw-admin
  EXPECT_EQ(nullptr, bin::enable_lock_refused(false, true));
  // raising N on a lock bucket stays allowed within the cap
  EXPECT_EQ(nullptr, bin::lock_config_change_refused(
      lock_days(30, "COMPLIANCE"), lock_days(60, "COMPLIANCE"), true, 3650));
  EXPECT_NE(nullptr, bin::lock_config_change_refused(
      lock_days(30, "COMPLIANCE"), lock_days(3651, "COMPLIANCE"), true, 3650));
}

static bin::SysRequestView svc(RGWOpType t, bool service_api = true,
                               std::vector<std::string> params = {})
{
  bin::SysRequestView v;
  v.op_type = t;
  v.service_api = service_api;
  v.params = std::move(params);
  return v;
}

// review 8089779704 follow-up 1: IAM / STS / SNS actions of system requests
// are reads only, with or without rgwx-uid
TEST(ObjlockBin, SysRequestServiceApiReadsOnly)
{
  const RGWOpType writes[] = {
    RGW_OP_CREATE_ROLE, RGW_OP_DELETE_ROLE, RGW_OP_MODIFY_ROLE_TRUST_POLICY,
    RGW_OP_PUT_ROLE_POLICY, RGW_OP_DELETE_ROLE_POLICY,
    RGW_OP_ATTACH_ROLE_POLICY, RGW_OP_DETACH_ROLE_POLICY, RGW_OP_TAG_ROLE,
    RGW_OP_UNTAG_ROLE, RGW_OP_UPDATE_ROLE,
    RGW_OP_PUT_USER_POLICY, RGW_OP_DELETE_USER_POLICY,
    RGW_OP_ATTACH_USER_POLICY, RGW_OP_DETACH_USER_POLICY,
    RGW_OP_CREATE_USER, RGW_OP_UPDATE_USER, RGW_OP_DELETE_USER,
    RGW_OP_CREATE_ACCESS_KEY, RGW_OP_UPDATE_ACCESS_KEY,
    RGW_OP_DELETE_ACCESS_KEY,
    RGW_OP_CREATE_GROUP, RGW_OP_UPDATE_GROUP, RGW_OP_DELETE_GROUP,
    RGW_OP_ADD_USER_TO_GROUP, RGW_OP_REMOVE_USER_FROM_GROUP,
    RGW_OP_PUT_GROUP_POLICY, RGW_OP_DELETE_GROUP_POLICY,
    RGW_OP_ATTACH_GROUP_POLICY, RGW_OP_DETACH_GROUP_POLICY,
    RGW_OP_CREATE_OIDC_PROVIDER, RGW_OP_DELETE_OIDC_PROVIDER,
    RGW_OP_ADD_CLIENTID_TO_OIDC_PROVIDER,
    RGW_OP_REMOVE_CLIENTID_FROM_OIDC_PROVIDER,
    RGW_OP_UPDATE_OIDC_PROVIDER_THUMBPRINT,
    RGW_STS_ASSUME_ROLE, RGW_STS_GET_SESSION_TOKEN,
    RGW_STS_ASSUME_ROLE_WEB_IDENTITY,
    RGW_OP_PUBSUB_TOPIC_CREATE, RGW_OP_PUBSUB_TOPIC_SET,
    RGW_OP_PUBSUB_TOPIC_DELETE,
  };
  for (auto t : writes) {
    EXPECT_TRUE(bin::service_api_op(t)) << t;
    EXPECT_FALSE(bin::service_api_read_op(t)) << t;
    for (bool multisite : {false, true}) {
      auto v = svc(t);
      v.multisite = multisite;
      EXPECT_NE(nullptr, bin::sys_request_refused(v, false)) << t;
      v.params = {"rgwx-uid"};
      EXPECT_NE(nullptr, bin::sys_request_refused(v, false)) << t;
      // classified by op type too, even if the request shape was missed
      v.service_api = false;
      EXPECT_NE(nullptr, bin::sys_request_refused(v, false)) << t;
    }
    // radosgw-admin
    EXPECT_EQ(nullptr, bin::sys_request_refused(svc(t), true)) << t;
  }
  const RGWOpType reads[] = {
    RGW_OP_GET_ROLE, RGW_OP_LIST_ROLES, RGW_OP_GET_ROLE_POLICY,
    RGW_OP_LIST_ROLE_POLICIES, RGW_OP_LIST_ATTACHED_ROLE_POLICIES,
    RGW_OP_LIST_ROLE_TAGS, RGW_OP_GET_USER_POLICY, RGW_OP_LIST_USER_POLICIES,
    RGW_OP_LIST_ATTACHED_USER_POLICIES, RGW_OP_GET_USER, RGW_OP_LIST_USERS,
    RGW_OP_LIST_ACCESS_KEYS, RGW_OP_GET_GROUP, RGW_OP_LIST_GROUPS,
    RGW_OP_LIST_GROUPS_FOR_USER, RGW_OP_GET_GROUP_POLICY,
    RGW_OP_LIST_GROUP_POLICIES, RGW_OP_LIST_ATTACHED_GROUP_POLICIES,
    RGW_OP_GET_OIDC_PROVIDER, RGW_OP_LIST_OIDC_PROVIDERS,
    RGW_OP_PUBSUB_TOPICS_LIST, RGW_OP_PUBSUB_TOPIC_GET,
  };
  for (auto t : reads) {
    EXPECT_TRUE(bin::service_api_op(t)) << t;
    EXPECT_EQ(nullptr, bin::sys_request_refused(svc(t), false)) << t;
    EXPECT_EQ(nullptr, bin::sys_request_refused(svc(t, true, {"rgwx-uid"}),
                                                false)) << t;
  }
  // a service API request whose op is unknown (a new upstream action): refused
  EXPECT_NE(nullptr, bin::sys_request_refused(svc(RGW_OP_UNKNOWN), false));
  // S3 bucket / object ops are not service API ops; unchanged
  for (auto t : {RGW_OP_CREATE_BUCKET, RGW_OP_PUT_OBJ, RGW_OP_GET_OBJ,
                 RGW_OP_PUT_BUCKET_OBJ_LOCK, RGW_OP_PUT_LC,
                 RGW_OP_PUBSUB_NOTIF_CREATE}) {
    EXPECT_FALSE(bin::service_api_op(t)) << t;
    EXPECT_EQ(nullptr, bin::sys_request_refused(svc(t, false, {"rgwx-uid"}),
                                                false)) << t;
  }
  // the rgwx-* allowlist still applies to the reads
  EXPECT_NE(nullptr, bin::sys_request_refused(
      svc(RGW_OP_LIST_ROLES, true, {"rgwx-version-id"}), false));
}
