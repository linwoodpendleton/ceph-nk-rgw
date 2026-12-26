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
  // the operator: anything
  EXPECT_EQ(nullptr, bin::client_retention_refused(true, lock_no_rule(), true,
      now + std::chrono::days(365 * 200), now, skew));
  EXPECT_EQ(nullptr, bin::client_retention_refused(true, l, true,
      now + std::chrono::days(365 * 200), now, skew));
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
  for (auto r : {"info", "usage", "account", "ratelimit", "user", "bucket",
                 "metadata"}) {
    EXPECT_FALSE(refused(r, "GET")) << r;
    EXPECT_FALSE(refused(r, "GET", false, true)) << r;
  }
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
