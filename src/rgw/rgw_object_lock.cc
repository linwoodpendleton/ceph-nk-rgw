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

const char* lock_config_change_refused(const RGWObjectLock& cur,
                                       const RGWObjectLock& next,
                                       bool system_request)
{
  if (!system_request) {
    return "the object lock configuration can only be set by the operator";
  }
  if (default_retention_too_long(next)) {
    return "the default retention period can be at most 36500 days or "
        "100 years";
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
                                     ceph::timespan slack)
{
  if (system_request || !lock_enabled) {
    return nullptr;
  }
  if (!lock.has_rule()) {
    return "this object lock bucket has no default retention yet; only the "
        "operator can set a retention in it";
  }
  if (!retention_within_default(lock, until, now, slack)) {
    return "retain-until date is later than the bucket's default retention "
        "period allows";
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

  /* reads, any zone */
  if (get && (r == "info" || r == "usage" || r == "account" ||
              r == "ratelimit" || r == "user" || r == "metadata")) {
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
