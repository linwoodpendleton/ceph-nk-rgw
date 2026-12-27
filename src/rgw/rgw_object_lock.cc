// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab ft=cpp
//
#include "rgw_object_lock.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <limits>

using namespace std;

void DefaultRetention::decode_xml(XMLObj *obj) {
  RGWXMLDecoder::decode_xml("Mode", mode, obj, true);
  if (mode.compare("GOVERNANCE") != 0 && mode.compare("COMPLIANCE") != 0) {
    throw RGWXMLDecoder::err("bad Mode in lock rule");
  }
  bool days_exist = RGWXMLDecoder::decode_xml("Days", days, obj);
  bool years_exist = RGWXMLDecoder::decode_xml("Years", years, obj);
  if ((days_exist && years_exist) || (!days_exist && !years_exist)) {
    throw RGWXMLDecoder::err("either Days or Years must be specified, but not both");
  }
}

void DefaultRetention::dump(Formatter *f) const {
  f->dump_string("mode", mode);
  if (days > 0) {
    f->dump_int("days", days);
  } else {
    f->dump_int("years", years);
  }
}

void DefaultRetention::dump_xml(Formatter *f) const {
  encode_xml("Mode", mode, f);
  if (days > 0) {
    encode_xml("Days", days, f);
  } else {
    encode_xml("Years", years, f);
  }
}

void ObjectLockRule::decode_xml(XMLObj *obj) {
  RGWXMLDecoder::decode_xml("DefaultRetention", defaultRetention, obj, true);
}

void ObjectLockRule::dump_xml(Formatter *f) const {
  encode_xml("DefaultRetention", defaultRetention, f);
}

void ObjectLockRule::dump(Formatter *f) const {
  f->open_object_section("default_retention");
  defaultRetention.dump(f);
  f->close_section();
}

void ObjectLockRule::generate_test_instances(std::list<ObjectLockRule*>& o) {
  ObjectLockRule *obj = new ObjectLockRule;
  o.push_back(obj);
}

void RGWObjectLock::decode_xml(XMLObj *obj) {
  string enabled_str;
  RGWXMLDecoder::decode_xml("ObjectLockEnabled", enabled_str, obj, true);
  if (enabled_str.compare("Enabled") != 0) {
    throw RGWXMLDecoder::err("invalid ObjectLockEnabled value");
  } else {
    enabled = true;
  }
  rule_exist = RGWXMLDecoder::decode_xml("Rule", rule, obj);
}

void RGWObjectLock::dump_xml(Formatter *f) const {
  if (enabled) {
    encode_xml("ObjectLockEnabled", "Enabled", f);
  }
  if (rule_exist) {
    encode_xml("Rule", rule, f);
  }
}

void RGWObjectLock::dump(Formatter *f) const {
  f->dump_bool("enabled", enabled);
  f->dump_bool("rule_exist", rule_exist);
  if (rule_exist) {
    f->open_object_section("rule");
    rule.dump(f);
    f->close_section();
  }
}

ceph::real_time RGWObjectLock::get_lock_until_date(const ceph::real_time& mtime) const {
  if (!rule_exist) {
    return ceph::real_time();
  }
  if (int days = get_days(); days > 0) {
    return mtime + std::chrono::days(days);
  }
  return mtime + std::chrono::years(get_years());
}

void RGWObjectLock::generate_test_instances(list<RGWObjectLock*>& o) {
  RGWObjectLock *obj = new RGWObjectLock;
  obj->enabled = true;
  obj->rule_exist = true;
  o.push_back(obj);
  obj = new RGWObjectLock;
  obj->enabled = false;
  obj->rule_exist = false;
  o.push_back(obj);
}

void RGWObjectRetention::decode_xml(XMLObj *obj) {
  RGWXMLDecoder::decode_xml("Mode", mode, obj, true);
  if (mode.compare("GOVERNANCE") != 0 && mode.compare("COMPLIANCE") != 0) {
    throw RGWXMLDecoder::err("bad Mode in retention");
  }
  string date_str;
  RGWXMLDecoder::decode_xml("RetainUntilDate", date_str, obj, true);
  boost::optional<ceph::real_time> date = ceph::from_iso_8601(date_str);
  if (boost::none == date) {
    throw RGWXMLDecoder::err("invalid RetainUntilDate value");
  }
  retain_until_date = *date;
}

void RGWObjectRetention::dump_xml(Formatter *f) const {
  encode_xml("Mode", mode, f);
  string date = ceph::to_iso_8601(retain_until_date);
  encode_xml("RetainUntilDate", date, f);
}

void RGWObjectLegalHold::decode_xml(XMLObj *obj) {
  RGWXMLDecoder::decode_xml("Status", status, obj, true);
  if (status.compare("ON") != 0 && status.compare("OFF") != 0) {
    throw RGWXMLDecoder::err("bad status in legal hold");
  }
}

void RGWObjectLegalHold::dump_xml(Formatter *f) const {
  encode_xml("Status", status, f);
}

bool RGWObjectLegalHold::is_enabled() const {
  return status.compare("ON") == 0;
}

namespace rgw::objlock_bin {

/* t + d, saturated at the largest real_time (uint64 nanoseconds) */
static ceph::real_time add_saturated(ceph::real_time t, ceph::timespan d)
{
  constexpr uint64_t max_ns = std::numeric_limits<uint64_t>::max();
  const uint64_t base = t.time_since_epoch().count();
  const uint64_t add = d.count();
  return ceph::real_time(ceph::timespan(add > max_ns - base ? max_ns : base + add));
}

/* the default retention period in seconds; int64 holds any int Days or
 * Years, where adding years(INT_MAX) to a real_time would overflow */
static int64_t default_period_seconds(const RGWObjectLock& lock)
{
  if (int days = lock.get_days(); days > 0) {
    return int64_t(days) * 86400;
  }
  return int64_t(std::max(lock.get_years(), 0)) *
      std::chrono::duration_cast<std::chrono::seconds>(std::chrono::years(1)).count();
}

std::optional<RGWObjectRetention>
retention_when_noncurrent(const RGWObjectLock& lock,
                          const RGWObjectRetention* existing,
                          ceph::real_time now, ceph::timespan slack)
{
  if (!lock.has_rule()) {
    return std::nullopt;
  }
  const ceph::real_time target = default_until(lock, now);
  ceph::real_time until = target;
  if (existing) {
    if (existing->get_mode() == "COMPLIANCE" &&
        add_saturated(existing->get_retain_until_date(), slack) >= target) {
      return std::nullopt;
    }
    until = std::max(until, existing->get_retain_until_date());
  }
  return RGWObjectRetention("COMPLIANCE", until);
}

bool default_retention_too_long(const RGWObjectLock& lock)
{
  if (!lock.has_rule()) {
    return false;
  }
  return lock.get_days() > max_default_days ||
         lock.get_years() > max_default_years;
}

ceph::real_time default_until(const RGWObjectLock& lock, ceph::real_time now)
{
  if (!lock.has_rule()) {
    return ceph::real_time();
  }
  constexpr uint64_t max_ns = std::numeric_limits<uint64_t>::max();
  const uint64_t secs = uint64_t(default_period_seconds(lock));
  if (secs > max_ns / 1000000000ull) {
    return ceph::real_time(ceph::timespan(max_ns));
  }
  return add_saturated(now, ceph::timespan(secs * 1000000000ull));
}

bool compliance_locked(const RGWObjectRetention* retention, ceph::real_time now)
{
  return retention && retention->get_mode() == "COMPLIANCE" &&
         retention->get_retain_until_date() > now;
}

bool expiry_blocked(const RGWObjectRetention* retention,
                    const RGWObjectLegalHold* legal_hold, ceph::real_time now)
{
  if (legal_hold && legal_hold->is_enabled()) {
    return true;
  }
  return retention && retention->get_retain_until_date() > now;
}

bool lowers_default_retention(const RGWObjectLock& cur,
                              const RGWObjectLock& next)
{
  if (!cur.has_rule()) {
    return false;
  }
  if (!next.has_rule()) {
    return true;
  }
  return default_period_seconds(next) < default_period_seconds(cur);
}

bool default_retention_exceeds(const RGWObjectLock& lock, int max_days)
{
  if (!lock.has_rule()) {
    return false;
  }
  const int64_t limit = std::max(max_days, 0);
  if (int days = lock.get_days(); days > 0) {
    return days > limit;
  }
  return int64_t(std::max(lock.get_years(), 0)) * 365 > limit;
}

/* the same rule again (period and mode)? */
static bool same_rule(const RGWObjectLock& a, const RGWObjectLock& b)
{
  return a.has_rule() && b.has_rule() && a.get_mode() == b.get_mode() &&
         a.get_days() == b.get_days() && a.get_years() == b.get_years();
}

const char* lock_config_change_refused(const RGWObjectLock& cur,
                                       const RGWObjectLock& next,
                                       bool system_request,
                                       int max_days)
{
  if (!system_request) {
    return "the object lock configuration can only be set by the operator";
  }
  if (default_retention_too_long(next)) {
    return "the default retention period can be at most 36500 days or "
        "100 years";
  }
  if (default_retention_exceeds(next, max_days) && !same_rule(cur, next)) {
    return "the default retention period is longer than this cluster "
        "allows (rgw_nk_objlock_max_days)";
  }
  if (!cur.has_rule()) {
    return nullptr; /* no default retention yet: setting one is allowed */
  }
  if (!next.has_rule()) {
    return "the default retention of this bucket can't be removed";
  }
  if (lowers_default_retention(cur, next)) {
    return "the default retention period of this bucket can't be lowered";
  }
  if (cur.get_mode() == "COMPLIANCE" && next.get_mode() != "COMPLIANCE") {
    return "the default retention mode of this bucket can't be changed "
        "from COMPLIANCE to GOVERNANCE";
  }
  return nullptr;
}

bool retention_within_default(const RGWObjectLock& lock, ceph::real_time until,
                              ceph::real_time now, ceph::timespan slack)
{
  if (!lock.has_rule()) {
    return true;
  }
  return until <= add_saturated(default_until(lock, now), slack);
}

const char* client_retention_refused(bool lock_enabled,
                                     const RGWObjectLock& lock,
                                     bool system_request,
                                     ceph::real_time until,
                                     ceph::real_time now,
                                     ceph::timespan slack,
                                     int max_days)
{
  if (!lock_enabled) {
    return nullptr;
  }
  if (lock.has_rule()) {
    if (!retention_within_default(lock, until, now, slack)) {
      return "retain-until date is later than the bucket's default retention "
          "period allows";
    }
    return nullptr;
  }
  if (!system_request) {
    return "this object lock bucket has no default retention yet; only the "
        "operator can set a retention in it";
  }
  const auto limit = add_saturated(
      add_saturated(now, std::chrono::days(std::max(max_days, 0))), slack);
  if (until > limit) {
    return "retain-until date is later than this cluster allows "
        "(rgw_nk_objlock_max_days)";
  }
  return nullptr;
}

const char* create_lock_bucket_refused(bool obj_lock_enabled,
                                       bool system_request)
{
  if (obj_lock_enabled && !system_request) {
    return "object lock buckets can only be created by the operator";
  }
  return nullptr;
}

const char* enable_lock_refused(bool lock_enabled, bool admin_tool)
{
  if (!lock_enabled && !admin_tool) {
    return "object lock can only be enabled when a bucket is created "
        "(x-amz-bucket-object-lock-enabled), not on an existing bucket";
  }
  return nullptr;
}

static std::atomic<bool> admin_tool_flag{false};

void set_admin_tool()
{
  admin_tool_flag.store(true);
}

bool admin_tool()
{
  return admin_tool_flag.load();
}

const char* remove_bypass_gc_refused(bool obj_lock_enabled, bool admin_tool)
{
  if (obj_lock_enabled && !admin_tool) {
    return "object lock buckets can't be removed with bypass-gc";
  }
  return nullptr;
}

const char* metadata_rest_change_refused(std::string_view type,
                                         bool admin_tool)
{
  if (admin_tool) {
    return nullptr;
  }
  if (type == "bucket" || type == "bucket.instance") {
    return "bucket entry points and bucket instances can't be changed or "
           "removed through the metadata API";
  }
  return "metadata can't be changed or removed through the admin API; the "
         "cluster root uses radosgw-admin";
}

const char* admin_rest_refused(const AdminRestView& v, bool admin_tool)
{
  if (admin_tool) {
    return nullptr;
  }
  const bool get = (v.method == "GET");
  const auto& r = v.resource;

  /* user info and metadata carry every secret key of a user (and OTP
   * seeds): never for user, metadata only for multisite sync (review
   * 8092888992 follow-up 1) */
  if (get && r == "user") {
    return "user information (with the user's secret keys) is not served "
           "through the admin API; the cluster root uses radosgw-admin";
  }
  if (get && r == "metadata" && !v.multisite) {
    return "metadata (with users' secret keys) is not served through the "
           "admin API on a zone that is not part of a multisite "
           "configuration; the cluster root uses radosgw-admin";
  }
  if (get && r == "metadata") {
    return nullptr; /* multisite metadata sync */
  }

  /* reads, any zone */
  if (get && (r == "info" || r == "usage" || r == "account" ||
              r == "ratelimit")) {
    return nullptr;
  }
  if (get && r == "bucket") {
    if (v.bucket_index) {
      return "bucket index checks and fixes are not accepted through the "
             "admin API; the cluster root uses radosgw-admin";
    }
    return nullptr;
  }

  /* multisite sync endpoints */
  if (r == "log" || r == "config" || r == "realm") {
    if (!v.multisite) {
      return "multisite sync endpoints are refused: this zone is not part "
             "of a multisite configuration";
    }
    if (get || (r == "log" && v.method == "POST")) {
      return nullptr;
    }
  }

  return "the admin API only accepts reads; changes are made by the cluster "
         "root with radosgw-admin";
}

const char* bucket_chown_refused(bool obj_lock_enabled, bool admin_tool)
{
  if (obj_lock_enabled && !admin_tool) {
    return "object lock buckets can't change their owner";
  }
  return nullptr;
}

const char* bucket_link_refused(const LinkView& v, bool admin_tool)
{
  if (admin_tool) {
    return nullptr;
  }
  if (v.source_lock) {
    return "object lock buckets can't be linked, moved or given to another "
           "owner through the admin API";
  }
  if (!v.source_is_current) {
    return "only the bucket instance a bucket name points to can be linked";
  }
  if (v.target_exists && (v.name_changes || !v.target_same_id)) {
    return "the bucket name is already in use";
  }
  return nullptr;
}

const char* bucket_unlink_refused(bool obj_lock_enabled, bool admin_tool)
{
  if (obj_lock_enabled && !admin_tool) {
    return "object lock buckets can't be unlinked through the admin API";
  }
  return nullptr;
}

const char* lock_bucket_index_fix_refused(bool obj_lock_enabled, bool fix,
                                          bool admin_tool)
{
  if (obj_lock_enabled && fix && !admin_tool) {
    return "the index of object lock buckets can't be fixed through the "
           "admin API";
  }
  return nullptr;
}

const char* period_post_refused(bool admin_tool)
{
  if (!admin_tool) {
    return "periods can't be pushed or committed through the admin API";
  }
  return nullptr;
}

const char* sys_bucket_instance_refused(bool has_bucket_instance,
                                        bool read_only_method,
                                        bool admin_tool)
{
  if (has_bucket_instance && !read_only_method && !admin_tool) {
    return "rgwx-bucket-instance is only accepted for reads";
  }
  return nullptr;
}

/* read-side parameters multisite data / metadata sync sends with GET and
 * HEAD requests to a peer zone (RGWRESTConn, rgw_rest_conn.cc) */
static bool sync_read_param(std::string_view p)
{
  static constexpr std::string_view read_params[] = {
    "rgwx-bucket-instance", "rgwx-perm-check-uid", "rgwx-prepend-metadata",
    "rgwx-stat", "rgwx-sync-manifest", "rgwx-sync-cloudtiered",
    "rgwx-skip-decrypt", "rgwx-if-not-replicated-to",
  };
  for (auto r : read_params) {
    if (p == r) {
      return true;
    }
  }
  return false;
}

/* the operator's settings of an object lock bucket (see SysRequestView) */
static bool sys_operator_op(RGWOpType t)
{
  switch (t) {
  case RGW_OP_PUT_BUCKET_OBJ_LOCK:
  case RGW_OP_PUT_LC:
  case RGW_OP_PUT_OBJ_RETENTION:
  case RGW_OP_DELETE_BUCKET:
    return true;
  default:
    return false;
  }
}

bool service_api_op(RGWOpType t)
{
  if (t >= RGW_OP_PUT_USER_POLICY && t <= RGW_OP_LIST_ATTACHED_GROUP_POLICIES) {
    return true; /* IAM: user policies, roles, users, access keys, groups */
  }
  if (t >= RGW_OP_CREATE_OIDC_PROVIDER &&
      t <= RGW_OP_UPDATE_OIDC_PROVIDER_THUMBPRINT) {
    return true;
  }
  switch (t) {
  case RGW_STS_ASSUME_ROLE:
  case RGW_STS_GET_SESSION_TOKEN:
  case RGW_STS_ASSUME_ROLE_WEB_IDENTITY:
  case RGW_OP_PUBSUB_TOPIC_CREATE:
  case RGW_OP_PUBSUB_TOPICS_LIST:
  case RGW_OP_PUBSUB_TOPIC_GET:
  case RGW_OP_PUBSUB_TOPIC_SET:
  case RGW_OP_PUBSUB_TOPIC_DELETE:
    return true;
  default:
    return false;
  }
}

bool service_api_read_op(RGWOpType t)
{
  switch (t) {
  case RGW_OP_GET_USER_POLICY:
  case RGW_OP_LIST_USER_POLICIES:
  case RGW_OP_LIST_ATTACHED_USER_POLICIES:
  case RGW_OP_GET_ROLE:
  case RGW_OP_LIST_ROLES:
  case RGW_OP_GET_ROLE_POLICY:
  case RGW_OP_LIST_ROLE_POLICIES:
  case RGW_OP_LIST_ATTACHED_ROLE_POLICIES:
  case RGW_OP_LIST_ROLE_TAGS:
  case RGW_OP_GET_USER:
  case RGW_OP_LIST_USERS:
  case RGW_OP_LIST_ACCESS_KEYS:
  case RGW_OP_GET_GROUP:
  case RGW_OP_LIST_GROUPS:
  case RGW_OP_LIST_GROUPS_FOR_USER:
  case RGW_OP_GET_GROUP_POLICY:
  case RGW_OP_LIST_GROUP_POLICIES:
  case RGW_OP_LIST_ATTACHED_GROUP_POLICIES:
  case RGW_OP_GET_OIDC_PROVIDER:
  case RGW_OP_LIST_OIDC_PROVIDERS:
  case RGW_OP_PUBSUB_TOPICS_LIST:
  case RGW_OP_PUBSUB_TOPIC_GET:
    return true;
  default:
    return false;
  }
}

const char* sys_request_refused(const SysRequestView& v, bool admin_tool,
                                std::string* param)
{
  if (admin_tool) {
    return nullptr;
  }
  if ((v.service_api || service_api_op(v.op_type)) &&
      !service_api_read_op(v.op_type)) {
    return "a system request may only read IAM, STS and topic (SNS) state; "
        "roles, policies, users, access keys, OIDC providers, topics and "
        "STS credentials are not created or changed with it";
  }
  for (const auto& p : v.params) {
    if (p == "rgwx-uid") {
      continue;
    }
    if (!v.multisite) {
      if (param) {
        *param = p;
      }
      return "a system request may not carry this rgwx-* parameter on a "
          "single site zone (only rgwx-uid)";
    }
    if (!v.lock_bucket) {
      continue; /* multisite, no object lock: as upstream */
    }
    if (p == "rgwx-zonegroup" || (v.read_only && sync_read_param(p))) {
      continue;
    }
    if (param) {
      *param = p;
    }
    return "a system request may not carry this rgwx-* parameter for an "
        "object lock bucket";
  }
  if (!v.lock_bucket || v.read_only) {
    return nullptr;
  }
  if (!sys_operator_op(v.op_type)) {
    return "a system request may only read an object lock bucket or change "
        "the operator's settings (object lock rule, lifecycle, retention "
        "extension, removing it when empty)";
  }
  if (!v.acts_as_owner) {
    return "a system request may only change an object lock bucket in its "
        "owner's name (rgwx-uid must be the bucket's owner)";
  }
  return nullptr;
}

const char* lock_lifecycle_refused(const std::vector<LcRuleView>& rules,
                                   int max_days, bool admin_tool)
{
  if (admin_tool) {
    return nullptr;
  }
  bool empties_bin = false;
  for (const auto& r : rules) {
    if (r.enabled && r.whole_bucket && !r.newer_noncurrent &&
        r.noncurrent_days >= 1 && r.noncurrent_days <= max_days) {
      empties_bin = true;
    }
    if (r.current_expiration) {
      return "a lifecycle rule of an object lock bucket may not expire "
          "current versions (only NoncurrentVersionExpiration, "
          "ExpiredObjectDeleteMarker and AbortIncompleteMultipartUpload)";
    }
    if (r.transition) {
      return "a lifecycle rule of an object lock bucket may not transition "
          "versions to another storage class";
    }
  }
  if (!empties_bin) {
    return "the lifecycle configuration of an object lock bucket must keep "
        "an enabled rule for the whole bucket that expires noncurrent "
        "versions (NoncurrentVersionExpiration within the cluster's "
        "rgw_nk_objlock_max_days, without NewerNoncurrentVersions)";
  }
  return nullptr;
}

const char* lock_lifecycle_delete_refused(bool lock_enabled, bool admin_tool)
{
  if (lock_enabled && !admin_tool) {
    return "the lifecycle configuration of an object lock bucket can't be "
        "removed (it empties the recycle bin); the operator replaces it";
  }
  return nullptr;
}

bool version_locked(const RGWObjectRetention* retention,
                    const RGWObjectLegalHold* legal_hold, ceph::real_time now)
{
  return expiry_blocked(retention, legal_hold, now);
}

const char* version_rewrite_refused(const VersionWriteView& v, bool admin_tool)
{
  if (admin_tool || !v.lock_enabled || v.instance.empty() ||
      v.inprocess_rewrite) {
    return nullptr;
  }
  if (v.instance == "null") {
    return "an object lock bucket doesn't accept writes to an explicit null "
        "version id";
  }
  if (!v.exists) {
    return nullptr;
  }
  if (v.bin_active) {
    return "a version of an object lock bucket can't be written again";
  }
  if (v.locked) {
    return "a locked version can't be written again";
  }
  return nullptr;
}

const char* marker_version_refused(bool lock_enabled,
                                   std::string_view marker_version_id,
                                   bool data_version_exists, bool admin_tool)
{
  if (admin_tool || !lock_enabled || marker_version_id.empty()) {
    return nullptr;
  }
  if (marker_version_id == "null") {
    return "an object lock bucket doesn't accept a delete marker with the "
        "null version id";
  }
  if (data_version_exists) {
    return "a delete marker can't take the version id of an existing version";
  }
  return nullptr;
}

bool same_instance(std::string_view a, std::string_view b)
{
  auto norm = [](std::string_view i) {
    return (i == "null") ? std::string_view() : i;
  };
  return norm(a) == norm(b);
}

bool already_extended(const std::optional<std::string>& extended,
                      std::string_view instance)
{
  return extended && same_instance(*extended, instance);
}

bool head_holds_current(bool exists, bool is_olh, bool has_manifest,
                        const OlhView* olh)
{
  if (!exists) {
    return false;
  }
  if (!is_olh) {
    return true; /* a plain head is the (null) current version */
  }
  if (!has_manifest) {
    return false; /* an OLH head without data: a delete marker or a pointer */
  }
  if (!olh) {
    return true; /* data and no OLH entry: keep it safe, treat as current */
  }
  return olh->exists && !olh->delete_marker && same_instance(olh->instance, "");
}

Currency version_currency(std::string_view instance, const OlhView* olh,
                          bool entry_current, bool entry_delete_marker)
{
  Currency c;
  if (olh) {
    c.current = olh->exists && same_instance(olh->instance, instance);
    c.delete_marker = c.current && olh->delete_marker;
  } else {
    c.current = entry_current;
    c.delete_marker = entry_delete_marker;
  }
  return c;
}

} // namespace rgw::objlock_bin
