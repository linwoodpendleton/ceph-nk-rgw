// -*- mode:C++; tab-width:8; c-basic-offset:2; indent-tabs-mode:t -*-
// vim: ts=8 sw=2 smarttab ft=cpp

#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include "common/ceph_time.h"
#include "rgw_op_type.h"
#include "common/iso_8601.h"
#include "rgw_xml.h"

class DefaultRetention
{
protected:
  std::string mode;
  int days;
  int years;

public:
  DefaultRetention(): days(0), years(0) {};

  int get_days() const {
    return days;
  }

  int get_years() const {
    return years;
  }

  std::string get_mode() const {
    return mode;
  }

  void encode(bufferlist& bl) const {
    ENCODE_START(1, 1, bl);
    encode(mode, bl);
    encode(days, bl);
    encode(years, bl);
    ENCODE_FINISH(bl);
  }

  void decode(bufferlist::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(mode, bl);
    decode(days, bl);
    decode(years, bl);
    DECODE_FINISH(bl);
  }
  void dump(Formatter *f) const;
  void decode_xml(XMLObj *obj);
  void dump_xml(Formatter *f) const;
};
WRITE_CLASS_ENCODER(DefaultRetention)

class ObjectLockRule
{
protected:
  DefaultRetention defaultRetention;
public:
  int get_days() const {
    return defaultRetention.get_days();
  }

  int get_years() const {
    return defaultRetention.get_years();
  }

  std::string get_mode() const {
    return defaultRetention.get_mode();
  }

  void encode(bufferlist& bl) const {
    ENCODE_START(1, 1, bl);
    encode(defaultRetention, bl);
    ENCODE_FINISH(bl);
  }

  void decode(bufferlist::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(defaultRetention, bl);
    DECODE_FINISH(bl);
  }

  void decode_xml(XMLObj *obj);
  void dump_xml(Formatter *f) const;
  void dump(Formatter *f) const;
  static void generate_test_instances(std::list<ObjectLockRule*>& o);
};
WRITE_CLASS_ENCODER(ObjectLockRule)

class RGWObjectLock
{
protected:
  bool enabled;
  bool rule_exist;
  ObjectLockRule rule;

public:
  RGWObjectLock():enabled(true), rule_exist(false) {}

  int get_days() const {
    return rule.get_days();
  }

  int get_years() const {
    return rule.get_years();
  }

  std::string get_mode() const {
    return rule.get_mode();
  }

  bool retention_period_valid() const {
    // DefaultRetention requires either Days or Years.
    // You can't specify both at the same time.
    // see https://docs.aws.amazon.com/AmazonS3/latest/API/RESTBucketPUTObjectLockConfiguration.html
    return (get_years() > 0) != (get_days() > 0);
  }

  bool has_rule() const {
    return rule_exist;
  }

  void encode(bufferlist& bl) const {
    ENCODE_START(1, 1, bl);
    encode(enabled, bl);
    encode(rule_exist, bl);
    if (rule_exist) {
      encode(rule, bl);
    }
    ENCODE_FINISH(bl);
  }

  void decode(bufferlist::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(enabled, bl);
    decode(rule_exist, bl);
    if (rule_exist) {
      decode(rule, bl);
    }
    DECODE_FINISH(bl);
  }

  void decode_xml(XMLObj *obj);
  void dump_xml(Formatter *f) const;
  ceph::real_time get_lock_until_date(const ceph::real_time& mtime) const;
  void dump(Formatter *f) const;
  static void generate_test_instances(std::list<RGWObjectLock*>& o);
};
WRITE_CLASS_ENCODER(RGWObjectLock)

class RGWObjectRetention
{
protected:
  std::string mode;
  ceph::real_time retain_until_date;
public:
  RGWObjectRetention() {}
  RGWObjectRetention(std::string _mode, ceph::real_time _date): mode(_mode), retain_until_date(_date) {}

  void set_mode(std::string _mode) {
    mode = _mode;
  }

  std::string get_mode() const {
    return mode;
  }

  void set_retain_until_date(ceph::real_time _retain_until_date) {
    retain_until_date = _retain_until_date;
  }

  ceph::real_time get_retain_until_date() const {
    return retain_until_date;
  }

  void encode(bufferlist& bl) const {
    ENCODE_START(2, 1, bl);
    encode(mode, bl);
    encode(retain_until_date, bl);
    ceph::round_trip_encode(retain_until_date, bl);
    ENCODE_FINISH(bl);
  }

  void decode(bufferlist::const_iterator& bl) {
    DECODE_START(2, bl);
    decode(mode, bl);
    decode(retain_until_date, bl);
    if (struct_v >= 2) {
      ceph::round_trip_decode(retain_until_date, bl);
    }
    DECODE_FINISH(bl);
  }

  void decode_xml(XMLObj *obj);
  void dump_xml(Formatter *f) const;
};
WRITE_CLASS_ENCODER(RGWObjectRetention)

class RGWObjectLegalHold
{
protected:
  std::string status;
public:
  RGWObjectLegalHold() {}
  RGWObjectLegalHold(std::string _status): status(_status) {}
  void set_status(std::string _status) {
    status = _status;
  }

  std::string get_status() const {
    return status;
  }

  void encode(bufferlist& bl) const {
    ENCODE_START(1, 1, bl);
    encode(status, bl);
    ENCODE_FINISH(bl);
  }

  void decode(bufferlist::const_iterator& bl) {
    DECODE_START(1, bl);
    decode(status, bl);
    DECODE_FINISH(bl);
  }

  void decode_xml(XMLObj *obj);
  void dump_xml(Formatter *f) const;
  bool is_enabled() const;
};
WRITE_CLASS_ENCODER(RGWObjectLegalHold)

/*
 * Object lock recycle bin: in a bucket with object lock enabled and a default
 * retention rule, a version that stops being current is locked COMPLIANCE
 * until at least now + the default retention period (see
 * RGWRados::objlock_bin_active()). These are the decisions, kept free of I/O
 * so they can be unit tested.
 */
namespace rgw::objlock_bin {

/* The retention a version needs once it is no longer current, or nullopt if
 * its existing retention already covers it. `slack` avoids rewriting a lock
 * that was set moments ago (by a concurrent request). */
std::optional<RGWObjectRetention>
retention_when_noncurrent(const RGWObjectLock& lock,
                          const RGWObjectRetention* existing,
                          ceph::real_time now, ceph::timespan slack);

/* The longest default retention period accepted (AWS has the same limits).
 * real_time counts nanoseconds in a uint64, so dates past about 2554 wrap
 * around; a much longer period would make every lock date wrong, and as a
 * period can't be lowered again the bucket would be stuck with it. */
inline constexpr int max_default_days = 36500;
inline constexpr int max_default_years = 100;

/* The default of rgw_nk_objlock_max_days: the longest default retention the
 * operator may set and the latest retain-until date it may give where a
 * bucket has no rule. Used as is when the option can't be read. */
inline constexpr int cluster_max_days = 3650;

/* Is the default retention of `lock` longer than the limits above? Checked
 * for everyone, also for the first rule of a bucket. */
bool default_retention_too_long(const RGWObjectLock& lock);

/* now + the default retention period of `lock`, saturated at the largest
 * real_time instead of wrapping around (a rule written before the limits
 * existed may be longer). real_time() if there is no rule. */
ceph::real_time default_until(const RGWObjectLock& lock, ceph::real_time now);

/* Does `retention` (nullptr: none) keep a version from being deleted by
 * anyone at `now`? COMPLIANCE only: a GOVERNANCE lock may be bypassed by a
 * request the driver can't see, that one is checked in rgw_op. Every lock
 * the bin writes is COMPLIANCE. */
bool compliance_locked(const RGWObjectRetention* retention, ceph::real_time now);

/* May the object expirer (Swift X-Delete-At / X-Delete-After) delete a
 * version with this retention / legal hold (nullptr: none)? Not while any
 * retention runs or a legal hold is on: the expirer can't bypass a lock. */
bool expiry_blocked(const RGWObjectRetention* retention,
                    const RGWObjectLegalHold* legal_hold, ceph::real_time now);

/* Would replacing the bucket's object lock configuration `cur` by `next`
 * lower or remove its default retention? Compares the periods, not dates,
 * so Days and Years compare the same at any time. */
bool lowers_default_retention(const RGWObjectLock& cur,
                              const RGWObjectLock& next);

/* Why replacing the bucket's object lock configuration `cur` by `next` is
 * refused, or nullptr if it is allowed. Only a system request (the
 * operator) may set an object lock configuration at all: the first rule of
 * a bucket created with object lock, or any later change (turning object
 * lock on for an existing bucket is refused for everyone,
 * enable_lock_refused()). Otherwise an owner key could set N to a hundred years as
 * the first rule (or raise it later), and as N can never be lowered again
 * that lock bomb would be permanent. Once the bucket has a default
 * retention, the operator may only raise the period or switch GOVERNANCE to
 * COMPLIANCE; nobody may lower or remove it or switch COMPLIANCE to
 * GOVERNANCE. A period above the limits (default_retention_too_long()) is
 * refused for everyone, and so is setting or raising it above `max_days`
 * (rgw_nk_objlock_max_days, default 3650): a leaked operator key must not
 * be able to plant a lock for decades. A rule that is not changed (the same
 * period and mode again) is accepted even if it is longer. */
const char* lock_config_change_refused(const RGWObjectLock& cur,
                                       const RGWObjectLock& next,
                                       bool system_request,
                                       int max_days = max_default_days);

/* Is the default retention of `lock` longer than `max_days` (the cluster's
 * rgw_nk_objlock_max_days; Years count as 365 days)? */
bool default_retention_exceeds(const RGWObjectLock& lock, int max_days);

/* Is a retention ending at `until` within now + default retention (+ slack
 * for client clock skew)? True if `lock` has no default retention; see
 * client_retention_refused() for what a client may set. */
bool retention_within_default(const RGWObjectLock& lock, ceph::real_time until,
                              ceph::real_time now, ceph::timespan slack);

/* Why a client may not set a retention ending at `until` on a version in a
 * bucket (x-amz-object-lock-* headers on PUT / COPY / CreateMultipartUpload,
 * PUT ?retention, or completing an upload that was created with such
 * headers), or nullptr if it may. `lock_enabled` / `lock`: the bucket's
 * object lock flag and configuration.
 * - with a default retention of N, up to now + N (+ slack), for everyone,
 *   system requests (the operator) included: NK's renewal extends locks to
 *   at most now + N, and a leaked operator key must not plant longer locks;
 * - in an object lock bucket without a default retention there is no N to
 *   cap by: clients can't set any retention (any date would be a lock
 *   bomb), system requests up to now + `max_days` (+ slack); on NK clusters
 *   the operator creates object lock buckets and sets their rule right
 *   away.
 * Buckets without object lock: nullptr, S3 refuses lock headers there. */
const char* client_retention_refused(bool lock_enabled,
                                     const RGWObjectLock& lock,
                                     bool system_request,
                                     ceph::real_time until,
                                     ceph::real_time now,
                                     ceph::timespan slack,
                                     int max_days = max_default_days);

/* Why a client may not create a bucket with object lock enabled
 * (x-amz-bucket-object-lock-enabled: true), or nullptr. Only the operator
 * (a system request) creates object lock buckets: their first rule decides
 * how long nobody can delete anything in them. */
const char* create_lock_bucket_refused(bool obj_lock_enabled,
                                       bool system_request);

/* Why turning object lock on for a bucket that exists without it is
 * refused, or nullptr (review 8089779704 follow-ups 2 and 3). Object lock is
 * only enabled when a bucket is created (CreateBucket with
 * x-amz-bucket-object-lock-enabled: true, operator only, see
 * create_lock_bucket_refused()); PutObjectLockConfiguration on a bucket
 * without it, and CreateBucket of an existing bucket without it with the
 * header, are refused for everyone below the cluster root, system requests
 * included. Otherwise a leaked operator key could turn any tenant's
 * versioned bucket into a lock bucket (a lock bomb on data that is already
 * there, removable only by the cluster root), and a lifecycle rule set
 * before (e.g. expiring current versions) would stay and keep moving files
 * into the bin. NK only ever creates lock buckets new. `lock_enabled`: the
 * bucket's object lock flag now. A bucket that has object lock may get its
 * first rule or a higher N (lock_config_change_refused()). radosgw-admin
 * may (it has no command for it anyway). */
const char* enable_lock_refused(bool lock_enabled, bool admin_tool);

/* radosgw-admin, the cluster root's tool, deletes objects as upstream Ceph
 * does: its deletions (rgw_remove_object(): object rm, bucket rm
 * --purge-objects, user rm --purge-data, ...) are not refused by the bin.
 * Only radosgw-admin's main() calls set_admin_tool(); the radosgw daemon
 * (S3, Swift, the admin REST API, lifecycle, the object expirer) never
 * does, so nothing that reaches the daemon over the network can bypass the
 * bin. */
void set_admin_tool();
bool admin_tool();

/* Why removing an object lock bucket with bypass-gc (the admin REST API's
 * DELETE /admin/bucket?purge-objects&bypass-gc, RadosBucket::
 * remove_bypass_gc()) is refused, or nullptr. bypass-gc deletes the RADOS
 * objects of every version directly, never through delete_obj() and so
 * never through the bin: in the daemon it is refused for every object lock
 * bucket before anything is deleted. radosgw-admin (`admin_tool`) may. */
const char* remove_bypass_gc_refused(bool obj_lock_enabled, bool admin_tool);

/* The admin REST API (/admin/..., reached over the network with admin,
 * caps or system keys) is default-deny for the parts that can change where
 * a bucket's name points or what an instance says about its data: anything
 * below the cluster root must not be able to destroy, hide, alias, rename or
 * unlock an object lock bucket (review 8081802518). radosgw-admin
 * (`admin_tool`), the cluster root's tool, is never refused by these.
 *
 * Why a metadata REST API PUT / DELETE of metadata type `type` is refused,
 * or nullptr. Every type is refused in the daemon (the entry point
 * allowlist, admin_rest_refused(), already refuses these requests; this is
 * the second layer):
 * - `bucket` (entry point: name -> bucket_id) and `bucket.instance` (bucket
 *   info: flags, object lock, index layout, marker): a PUT can point a name
 *   at another instance, or create a new instance that shares an existing
 *   bucket's index and data (same bucket_id / marker) without the object
 *   lock flag; a DELETE hides a bucket;
 * - `user` and `account` (review 8083755687): a DELETE of a lock bucket's
 *   owner drops its bucket list (`<uid>.buckets`), so the bucket disappears
 *   from its tenant; a PUT with account_id moves the owner into an account;
 * - the other types (roles, topic, group, otp, ...) have no use over the
 *   network on an NK cluster either.
 * Nothing on an NK cluster uses them (NK runs radosgw-admin; multisite
 * metadata sync writes in-process). */
const char* metadata_rest_change_refused(std::string_view type,
                                         bool admin_tool);

/* What /admin/bucket?link (RGWBucketAdminOp::link()) is about to do. */
struct LinkView {
  bool source_lock = false;      /* the instance being linked has object lock */
  bool source_is_current = true; /* it is the instance its own name points to
                                  * (false: bucket-id names another instance,
                                  * or its name has no entry point) */
  bool name_changes = false;     /* new-bucket-name / another tenant */
  bool target_exists = false;    /* the target name has an entry point */
  bool target_same_id = false;   /* ... and it points to this bucket_id */
};

/* Why /admin/bucket?link is refused, or nullptr. In the daemon:
 * - an object lock bucket is never linked: not moved to another name or
 *   tenant (that removes the old name's entry point), not given to another
 *   owner (the tenant would lose it);
 * - only the instance a name points to now can be linked (bucket-id naming
 *   a stale or orphan instance could re-point a name or make an alias of
 *   another bucket's data);
 * - the link may not take over a name that exists and points elsewhere
 *   (renaming onto an existing name overwrote its entry point and hid that
 *   bucket, review 8081802518 #2). */
const char* bucket_link_refused(const LinkView& v, bool admin_tool);

/* Why /admin/bucket (POST, unlink) of a bucket is refused, or nullptr. An
 * unlinked object lock bucket disappears from its tenant's bucket list (and
 * then from NK's panel), and its owner can be removed without purge-data. */
const char* bucket_unlink_refused(bool obj_lock_enabled, bool admin_tool);

/* Why GET /admin/bucket?index&fix=true on a bucket is refused, or nullptr.
 * fix rewrites the bucket index (stale entries, multipart entries, header
 * stats, tag timeout); not needed over the network for object lock
 * buckets. Checking without fix is not refused. */
const char* lock_bucket_index_fix_refused(bool obj_lock_enabled, bool fix,
                                          bool admin_tool);

/* Why POST /admin/realm/period (period push / commit over the network) is
 * refused, or nullptr. A pushed period can make this zone a non-master
 * (metadata sync then writes the bucket instances a remote "master" serves,
 * in-process) or change zonegroup placement / tiers. NK clusters are single
 * site; the cluster root runs radosgw-admin period commands locally. */
const char* period_post_refused(bool admin_tool);

/* The admin REST API entry point (RGWREST::get_handler(), every request
 * whose REST manager is the admin resource or below it, after the handler
 * parsed the query string and before the request is authenticated) is an
 * ALLOWLIST: everything that reaches the daemon over the network is below
 * the cluster root, so a request is refused (403) unless it is on this short
 * list of reads. Upstream's caps checks still apply to what is allowed.
 *
 *   any zone:  GET /admin/info, /admin/usage, /admin/account,
 *              /admin/ratelimit, /admin/bucket (info, stats, list, policy;
 *              not ?index, which checks and fixes the bucket index)
 *   multisite: GET /admin/log, /admin/config, /admin/realm (and
 *   zones only /admin/realm/period), /admin/metadata (list, get, myself),
 *              POST /admin/log (mdlog lock / unlock, notify); the sync
 *              endpoints peer zones call. A zone that is not part of a
 *              multisite configuration refuses them.
 *
 * Never, on any zone: GET /admin/user (info, list, quota). Its answer, and
 * the answer of GET /admin/metadata/user?key= (or ?myself, which reads the
 * user a system request names with rgwx-uid), carries every S3 / Swift
 * secret key of the user (review 8092888992 follow-up 1): a short-lived
 * operator key read the tenants' keys, which stay valid after the operator
 * user is removed. GET /admin/metadata/otp carries TOTP seeds. Nothing is
 * stripped from the answers; the reads are refused (NK reads users with
 * radosgw-admin). Metadata sync of a multisite zone needs the metadata
 * reads, and its peers' system keys already hold the same metadata.
 *
 * Everything else (every PUT / POST / DELETE: user create / modify / rm,
 * keys, caps, quota, link / unlink, bucket rm, ?object, ?sync, ratelimit
 * and quota set, metadata put / rm, account create / modify / rm, usage
 * trim, log trim, period push) is refused: NK makes no admin REST calls (it
 * runs radosgw-admin, the cluster root's tool, which this never refuses).
 * New upstream resources are refused until they are reviewed. */
struct AdminRestView {
  std::string_view resource;  /* top-level resource below /admin ("user",
                               * "bucket", ...; "" = /admin itself) */
  std::string_view method;    /* "GET", "PUT", "POST", "DELETE", "HEAD", ... */
  bool bucket_index = false;  /* /admin/bucket?index (index check / fix) */
  bool multisite = false;     /* this zone syncs with other zones or
                               * zonegroups */
};

/* Why an admin REST request is refused at the entry point, or nullptr. */
const char* admin_rest_refused(const AdminRestView& v, bool admin_tool);

/* Why RadosBucket::chown() of a bucket is refused, or nullptr. In the daemon
 * an object lock bucket never changes its owner: every path that does
 * (/admin/bucket?link, /admin/user with account-id -> adopt_user_buckets(),
 * a metadata PUT of the owner) goes through chown(), and a new owner takes
 * the bucket away from its tenant (review 8083755687 #2). radosgw-admin
 * (`admin_tool`) may. */
const char* bucket_chown_refused(bool obj_lock_enabled, bool admin_tool);

/* Why a system request that names a bucket instance (rgwx-bucket-instance)
 * is refused, or nullptr. That addresses an instance by bucket_id, not the
 * one the name points to; for anything but GET / HEAD it is refused (nothing
 * in Ceph v20 sends it; a stale instance without the object lock flag that
 * shares a lock bucket's data would bypass every lock check). */
const char* sys_bucket_instance_refused(bool has_bucket_instance,
                                        bool read_only_method,
                                        bool admin_tool);

/* A request authenticated by a system user (s->system_request: NK's
 * short-lived operator key, a multisite peer, a forwarded request; also with
 * rgwx-uid, which only changes whose name it acts in) is checked once, after
 * the bucket was loaded and before verify_permission() / execute()
 * (rgw_process_authenticated()). Two allowlists, review 8085640514:
 *
 * 1. rgwx-* query parameters (they change what a system request does: the
 *    version id / epoch it writes, the zone it copies from, the bucket
 *    instance it addresses, ...):
 *    - rgwx-uid: always (NK acts in the tenant's name with it);
 *    - single site zone: nothing else. Nothing in Ceph sends the others to
 *      a zone without peers (multisite data sync fetches objects in-process
 *      with fetch_remote_obj(), it doesn't PUT them here);
 *    - multisite zone, bucket without object lock: as upstream;
 *    - multisite zone, object lock bucket: rgwx-zonegroup (requests
 *      forwarded to the metadata master), and for GET / HEAD the read-side
 *      sync parameters (bucket-instance, perm-check-uid, prepend-metadata,
 *      stat, sync-manifest, sync-cloudtiered, skip-decrypt,
 *      if-not-replicated-to). Never version-id, versioned-epoch,
 *      source-zone, copy-if-newer, no-precondition-error or anything new.
 * 2. Operations on an object lock bucket (it exists and has object lock
 *    enabled): GET / HEAD / OPTIONS, and the operator's bucket settings NK
 *    needs: PutObjectLockConfiguration (raise N, capped), PutBucketLifecycle
 *    (rules are checked, lock_lifecycle_refused()), PutObjectRetention
 *    (extend only, capped) and DeleteBucket (upstream refuses it unless the
 *    bucket is empty), and only in the owner's name: the request must carry
 *    rgwx-uid and it must name the bucket's owner (`acts_as_owner`; review
 *    8105949267: a leaked operator key acted as any rgwx-uid on any lock
 *    bucket). DeleteBucketLifecycle is refused (the bin would never be
 *    emptied; lock_lifecycle_delete_refused()). Everything else is refused:
 *    PUT / POST / COPY of objects, multipart, DELETE of objects or
 *    versions, multi-object delete, ACLs, bucket policy, tags, legal hold,
 *    replication, notifications, versioning, a CreateBucket of the existing
 *    name, and any operation added upstream later. Tenants do these with
 *    their own keys, where the bin applies.
 *
 * 3. IAM, STS and SNS topic actions (review 8089779704 follow-up 1): a
 *    system request may only read (Get* / List*: roles, role policies,
 *    users, access key lists, groups, OIDC providers, topics). Every write
 *    is refused, with or without rgwx-uid: CreateRole, PutRolePolicy,
 *    AttachRolePolicy, CreateUser / CreateAccessKey / ... through IAM,
 *    OIDC providers, groups, user policies, topics, and every STS action
 *    (AssumeRole, GetSessionToken, ...: they mint credentials). NK's
 *    short-lived operator key needs none of them, and what they create
 *    (a role with s3:* that trusts anyone, a topic, an OIDC provider)
 *    outlives the key: removing the operator user would not remove it. New
 *    upstream actions are refused until they are reviewed (the reads are an
 *    allowlist of op types, service_api_read_op()).
 *
 * radosgw-admin (`admin_tool`) never goes through here. */
struct SysRequestView {
  bool lock_bucket = false;   /* the bucket exists and has object lock */
  bool service_api = false;   /* an IAM, STS or SNS (topic) action: a POST
                               * without a bucket that carries Action= */
  bool read_only = false;     /* GET / HEAD / OPTIONS */
  RGWOpType op_type = RGW_OP_UNKNOWN;
  bool multisite = false;     /* this zone syncs with other zones */
  std::vector<std::string> params; /* rgwx-* query parameter names */
  bool acts_as_owner = false; /* the request carries rgwx-uid and it names
                               * the owner of the (object lock) bucket */
};

/* Why a system request is refused, or nullptr. `param` (if not nullptr)
 * gets the rgwx-* parameter that was refused, if any. */
const char* sys_request_refused(const SysRequestView& v, bool admin_tool,
                                std::string* param = nullptr);

/* Is `t` an IAM, STS, OIDC provider or SNS topic op (the service APIs a
 * POST without a bucket reaches with Action=)? */
bool service_api_op(RGWOpType t);

/* Is `t` one of the service API reads a system request may do (Get* /
 * List* of IAM, OIDC providers and topics; no STS action is a read)? */
bool service_api_read_op(RGWOpType t);

/* A lifecycle rule as far as object lock buckets care. */
struct LcRuleView {
  bool current_expiration = false; /* Expiration Days / Date: expires the
                                    * current version */
  bool transition = false;         /* Transition / NoncurrentVersionTransition:
                                    * rewrites versions to another storage
                                    * class (or a cloud tier) */
  bool enabled = false;            /* Status Enabled */
  bool whole_bucket = false;       /* no filter: no prefix, tags, flags or
                                    * size conditions */
  int noncurrent_days = 0;         /* NoncurrentVersionExpiration
                                    * NoncurrentDays (0 = none) */
  bool newer_noncurrent = false;   /* NewerNoncurrentVersions: keeps that
                                    * many noncurrent versions forever */
};

/* Why a lifecycle configuration with these rules is refused for an object
 * lock bucket, or nullptr. Clients can't set one at all
 * (objlock_bin_lifecycle_allowed() in rgw_op.cc); the operator's (system)
 * rules may only clean up the bin: NoncurrentVersionExpiration (a version
 * locked by the bin isn't deleted before its lock runs out),
 * ExpiredObjectDeleteMarker and AbortIncompleteMultipartUpload. A rule that
 * expires current versions moves every file into the bin without anyone
 * deleting it (a leaked operator key would empty the bucket N days later);
 * transitions rewrite locked versions in place.
 *
 * And the configuration must keep the rule that empties the bin (review
 * 8105949267: removing it is refused, lock_lifecycle_delete_refused()): at
 * least one enabled rule for the whole bucket with NoncurrentVersionExpiration
 * of 1..`max_days` days (`max_days` = rgw_nk_objlock_max_days, the cap of N)
 * and without NewerNoncurrentVersions. Otherwise replacing the rules with a
 * disabled one, one for a prefix nobody uses, or one of 100 years would do
 * what the refused DELETE does: the bin is never emptied and fills the
 * tenant's quota. */
const char* lock_lifecycle_refused(const std::vector<LcRuleView>& rules,
                                   int max_days, bool admin_tool);

/* Why DeleteBucketLifecycle of a bucket is refused, or nullptr: in an object
 * lock bucket nobody below the cluster root removes the lifecycle
 * configuration (tenants, --admin users and system keys alike); the operator
 * replaces it with PutBucketLifecycle (lock_lifecycle_refused()). */
const char* lock_lifecycle_delete_refused(bool lock_enabled, bool admin_tool);

/* Why a write of version `instance` (the bucket index instance it is
 * linked as) in an object lock bucket is refused, or nullptr. This is the
 * RADOS layer under every write (_do_write_meta(): PUT, COPY, POST,
 * CompleteMultipart, whatever set the instance): a version that exists is
 * never written again, its data and attributes stay what they are, unless
 * - `inprocess_rewrite`: a lifecycle transition or a restore from a cloud
 *   tier, which keep the version's attributes (flagged by the daemon's own
 *   code, no request can set it), or
 * - the bucket has no recycle bin (`bin_active` false: no default
 *   retention) and the version is not locked (no retention running, no
 *   legal hold).
 * `exists`: the version's head object exists. "null" (an explicit null
 * version id) is refused in object lock buckets: the null version lives in
 * the key's head object. radosgw-admin may. */
struct VersionWriteView {
  bool lock_enabled = false;
  bool bin_active = false;
  std::string_view instance;
  bool exists = false;
  bool locked = false;  /* retention running or legal hold on */
  bool inprocess_rewrite = false;
};
const char* version_rewrite_refused(const VersionWriteView& v, bool admin_tool);

/* Is a version with this retention / legal hold (nullptr: none) locked at
 * `now`? Any mode: GOVERNANCE too (a rewrite is not a governance bypass). */
bool version_locked(const RGWObjectRetention* retention,
                    const RGWObjectLegalHold* legal_hold, ceph::real_time now);

/* Why a delete marker with an explicit version id (marker_version_id,
 * set by multisite sync in-process; over the network only by rgwx-version-id,
 * which sys_request_refused() refuses) is refused in an object lock bucket,
 * or nullptr. A marker linked under the id of an existing version replaces
 * that version's index entry and removes its head object (review
 * 8085640514). `data_version_exists`: the id is a version with data (its
 * index entry is not a delete marker, or its head object exists). "null" is
 * refused. radosgw-admin may. */
const char* marker_version_refused(bool lock_enabled,
                                   std::string_view marker_version_id,
                                   bool data_version_exists, bool admin_tool);

/* Instances "" and "null" both name the null version. */
bool same_instance(std::string_view a, std::string_view b);

/* The version the bin extended before a link, if any (nullopt: none).
 * An empty string is the null version, not "nothing extended". */
bool already_extended(const std::optional<std::string>& extended,
                      std::string_view instance);

/* The bucket index OLH entry of a key, as far as the bin cares. */
struct OlhView {
  bool exists = false;        /* false once every version is gone */
  bool delete_marker = false; /* the current version is a delete marker */
  std::string instance;       /* the current version ("" = null) */
};

/* Does the head object of a key, as get_current_version_state() returns it,
 * hold the current version? A plain head (never versioned) does; an OLH head
 * holds data only for the null version (it has a manifest then), and that is
 * current only if the OLH entry (`olh`, nullptr if there is none) says the
 * current version is the null one and not a delete marker. */
bool head_holds_current(bool exists, bool is_olh, bool has_manifest,
                        const OlhView* olh);

/* Is version `instance` the current one, and is it a delete marker? Decided
 * from the OLH entry when there is one (`olh`). The bucket index instance
 * entry of the null version is read by its plain key, which in a versioned
 * key is the version marker; that has no FLAG_VER, so
 * rgw_bucket_dir_entry::is_current() is true for it even when the null
 * version is long noncurrent. `entry_current` / `entry_delete_marker` are
 * used only for a key without an OLH entry (a plain, never versioned key). */
struct Currency {
  bool current = false;
  bool delete_marker = false;
};
Currency version_currency(std::string_view instance, const OlhView* olh,
                          bool entry_current, bool entry_delete_marker);

} // namespace rgw::objlock_bin
