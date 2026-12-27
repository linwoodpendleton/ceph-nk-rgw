# ceph-nk: NodeKeeper's RGW patches (object lock recycle bin)

Private fork of Ceph v20.2.4 (branch `nk/v20.2.4`). Only RGW is patched.
Design and review history: NodeKeeper's internal review (the `review <number>`
references in comments).

## Threat model

A compromised key below the cluster root (a tenant's S3 / Swift key, a key
with admin caps, an `--admin` user, a system user) must not be able to
destroy, hide, alias, rename, re-own or unlock the data in an object lock
bucket. Only the cluster root's (patched) `radosgw-admin` may force-delete.
Everything that reaches the `radosgw` daemon over the network is below the
cluster root; `radosgw-admin` sets `rgw::objlock_bin::set_admin_tool()` and is
never refused by these patches.

## Object lock buckets (summary)

- A version that stops being current (delete marker, overwrite, copy,
  multipart complete, POST upload, lifecycle expiry) is locked COMPLIANCE
  until max(its lock, now + N days), N = the bucket's default retention.
- Nobody can lower N; clients can't set a lock longer than N; non-system
  users can't change or delete lifecycle, versioning or the lock rule.
- Object lock is only turned on when a bucket is created (CreateBucket with
  `x-amz-bucket-object-lock-enabled: true`, operator only). PutObjectLock-
  Configuration on a bucket without object lock, and CreateBucket of an
  existing bucket without it with that header, are refused (403) for every
  key below the cluster root, system keys included
  (`enable_lock_refused()`, review 8089779704 follow-ups 2 / 3): a leaked
  operator key can't turn a tenant's existing versioned bucket into a lock
  bucket, and a lifecycle rule set before can't survive into one. A lock
  bucket may get its first rule and a higher N (capped, see Lock bombs).
- Admin REST purge / bypass-gc, unlink, link, rename, index fix, metadata
  writes and period push are refused in the daemon.

## Admin REST API: allowlist at the entry point

`RGWREST::get_handler()` checks every request whose REST manager is the admin
resource (`rgw_admin_entry`, default `/admin`) or below it, after the handler
parsed the query string and before authentication
(`rgw::objlock_bin::admin_rest_refused()`). A request that is not on this
list gets 403 AccessDenied with the reason in `Message`:

| Zone | Allowed (upstream caps checks still apply) |
|---|---|
| any | `GET /admin/info` |
| any | `GET /admin/usage` |
| any | `GET /admin/account` |
| any | `GET /admin/ratelimit` |
| any | `GET /admin/bucket` (info, stats, list, `?policy`); **not** `?index` (check / fix) |
| multisite only | `GET /admin/metadata` (list, `?key=`, `?myself`) |
| multisite only | `GET /admin/log`, `GET /admin/config`, `GET /admin/realm`, `GET /admin/realm/period` |
| multisite only | `POST /admin/log` (mdlog lock / unlock, notify) |

"Multisite" = the zone has a connection to another zone in its zonegroup or
to another zonegroup in its period. NK clusters are single site, so the sync
endpoints are refused there.

`GET /admin/user` (info, `?list`, `?quota`) is refused on every zone, and
`GET /admin/metadata` on single site zones (review 8092888992 follow-up 1):
their answers carry every S3 / Swift secret key of a user (`?myself` reads
the user a system request names with `rgwx-uid`), and the metadata `otp`
section carries TOTP seeds. A short-lived operator key could read the
tenants' long-lived keys, which stay valid after the operator user is
removed. The reads are refused rather than filtered (nothing to miss in a
dump). Multisite metadata sync needs the metadata reads; a peer zone's
system key holds the same metadata anyway.

Everything else is refused, for every key: every PUT / POST / DELETE (user
create / modify / rm, keys, subusers, caps, quota, link / unlink, bucket rm,
`?object`, `?sync`, ratelimit set, metadata put / rm, account create / modify
/ rm, usage trim, log trim, period push), `HEAD` / `OPTIONS`, and any
resource added upstream later until it is reviewed.

NodeKeeper makes no admin REST calls: it manages users, keys, quota and
stats with `radosgw-admin` and uses S3 (a short-lived system user with
`rgwx-uid`, see below) for lock buckets, object lock and lifecycle. Tools that write through the
admin REST API (e.g. the mgr dashboard's RGW user / bucket management) stop
working, and so do its RGW user views (user info is not served); its bucket
views keep working. A multisite secondary that forwards admin writes to its
master is not supported.

Second layer (in case a path bypasses the entry point):

- metadata REST PUT / DELETE: refused for every type
  (`metadata_rest_change_refused()`);
- `RadosBucket::chown()`: refused for object lock buckets
  (`bucket_chown_refused()`; covers link, adopt_user_buckets on
  `account-id`, ...);
- `?link` / `?unlink` / `?index&fix` / bypass-gc / period POST /
  `rgwx-bucket-instance` writes: refused by the per-handler checks of the
  earlier rounds.

## System requests (review 8085640514): allowlists

A system key (`system: true` user) used to be able to rewrite or destroy
locked versions in place with `rgwx-version-id` / `rgwx-versioned-epoch` on
PutObject, CopyObject, CompleteMultipartUpload and DeleteObject. Closed as a
class, in two layers.

**rgw_process (`rgw::objlock_bin::sys_request_refused()`).** Every request
with `s->system_request` is checked in `rgw_process_authenticated()`
before its parameters are read, again after the bucket is loaded and before
the op runs any of its code, and once more after `init_processing()` (POST
object authenticates its signed form there). CreateBucket loads its bucket
only in `execute()` and refuses a system request on an existing lock bucket
there. 403 with the reason otherwise:

| rgwx-* query parameter | single site zone | multisite, bucket without object lock | multisite, object lock bucket |
|---|---|---|---|
| `rgwx-uid` | yes | yes | yes |
| `rgwx-zonegroup` | no | yes | yes |
| read-side sync params on GET / HEAD (`bucket-instance`, `perm-check-uid`, `prepend-metadata`, `stat`, `sync-manifest`, `sync-cloudtiered`, `skip-decrypt`, `if-not-replicated-to`) | no | yes | yes |
| `version-id`, `versioned-epoch`, `source-zone`, `copy-if-newer`, `no-precondition-error`, anything new | no | yes (upstream) | no |

Nothing in Ceph v20 sends `version-id`, `versioned-epoch`, `source-zone`,
`copy-if-newer` or `no-precondition-error` over REST: multisite data sync
fetches objects and creates delete markers in-process
(`fetch_remote_obj()`, `RGWAsyncRemoveObj`).

What a system request may do to an **object lock bucket** (it exists and has
object lock enabled), on any zone: GET / HEAD / OPTIONS, and the operator
settings NK needs, **only in the owner's name**: the request carries
`rgwx-uid` and it names the bucket's owner (review 8105949267; a system
request without `rgwx-uid`, or acting as another user, is refused):

| Operation | Limits |
|---|---|
| PutObjectLockConfiguration | raise N only; never lower / remove / weaken; capped by `rgw_nk_objlock_max_days` (default 3650; unchanged rule accepted) |
| PutBucketLifecycle | rules may only clean the bin: NoncurrentVersionExpiration, ExpiredObjectDeleteMarker, AbortIncompleteMultipartUpload; no current-version Expiration, no transitions; and the configuration must keep the rule that empties the bin: enabled, whole bucket (no filter), NoncurrentVersionExpiration of 1..`rgw_nk_objlock_max_days` days, no NewerNoncurrentVersions |
| DeleteBucketLifecycle | **no** (for every key below the cluster root: the bin would never be emptied; review 8105949267) |
| PutObjectRetention | extend only (no governance bypass for system requests); within now + N (+15 min) |
| DeleteBucket | upstream refuses it unless the bucket is empty (NK's rollback of a failed create) |

**IAM, STS and SNS topics (review 8089779704 follow-up 1).** A system
request (with or without `rgwx-uid`) may only read them: Get* / List* of
roles, role / user / group policies, users, access key lists, groups, OIDC
providers and topics (an allowlist of op types, `service_api_read_op()`).
Every write is refused at the first gate: CreateRole, PutRolePolicy,
AttachRolePolicy, UpdateAssumeRolePolicy, CreateUser / CreateAccessKey /
... through IAM, groups, user policies, OIDC providers, CreateTopic /
SetTopicAttributes / DeleteTopic, and every STS action (AssumeRole,
GetSessionToken, AssumeRoleWithWebIdentity mint credentials). What these
create outlives the short-lived operator user (`user rm` doesn't remove a
role or a topic); NK needs none of them. New upstream actions are refused
until reviewed. Keys that are not system keys keep upstream's IAM / STS
behaviour (their own caps / account permissions); STS stays off on NK
clusters. Cost: a multisite secondary forwards IAM / topic writes to the
metadata master as system requests; the master refuses them (NK clusters
are single site; make such changes on the master or with radosgw-admin).

Everything else is refused for system requests on a lock bucket: PUT / POST
/ COPY of objects, multipart, object / version DELETE, multi-object delete,
ACLs, bucket policy, tags, legal hold, versioning, replication,
notifications, CreateBucket of the existing name, and any operation added
upstream later. Tenants do these with their own keys, where the bin applies.
Creating a new bucket with object lock stays operator-only
(`create_lock_bucket_refused()`).

**RADOS layer (under every write, also in-process).**

- `RGWRados::Object::Write::_do_write_meta()`: in an object lock bucket a
  version that exists is never written again (with a default retention:
  always; without one: while it is locked by a retention of any mode or a
  legal hold); an explicit `null` version id is refused. Only the daemon's
  own lifecycle transition and cloud restore (which keep the version's
  attributes) set `meta.objlock_bin_rewrite`; no request can set it.
  radosgw-admin (`admin_tool()`) may.
- `RGWRados::Object::Delete::delete_obj()`: a delete marker with an explicit
  version id (`marker_version_id`) may not take the id of a version with
  data (index entry that is not a delete marker, or a head object), nor
  `null`.

Multisite is not supported for lock buckets beyond this: a peer that
re-fetches a version that already exists here is refused.

## Lock bombs

- `rgw_nk_objlock_max_days` (int, default 3650, 1..36500): the longest
  default retention anyone may set or raise to, system keys included. Only
  the cluster root changes it:
  `ceph config set client.rgw rgw_nk_objlock_max_days <days> --force`
  (`--force` because the monitors run the upstream image and don't know the
  option). The option is compiled into libceph-common, so the nk image ships
  its libceph-common.so.2 (built from this tree) next to radosgw. A radosgw
  that runs against a libceph-common without the option, or reads a value
  outside 1..36500, uses 3650; it never aborts on it.
- Retention set on single versions: within now + N (+15 min) for everyone,
  system requests included; in a lock bucket without a default rule:
  clients none, system requests within now + `rgw_nk_objlock_max_days`.
- System requests can't write data into lock buckets at all (quota doesn't
  apply to system requests upstream, so this also closes "fill the cluster
  with undeletable data").

## NodeKeeper: what it needs, and the operator key (design, 12-26)

What NK does on a lock bucket:

| Need | How |
|---|---|
| create a tenant's lock bucket with a default rule | S3 as operator: PUT bucket with `x-amz-bucket-object-lock-enabled` + PUT `?object-lock` (system key + `rgwx-uid=<tenant>`) |
| raise N | S3 as operator: PUT `?object-lock` |
| set the keep-period lifecycle rule | S3 as operator in the tenant's name: PUT `?lifecycle` (tenants are refused; nobody removes it, the keep period is at most `rgw_nk_objlock_max_days`) |
| extend retention (s3guard renewal, off by default) | S3 with the **tenant's** key: PUT `?retention&versionId` (within now + N) |
| users, keys, quota, stats, bucket stats, purge on bucket removal | `radosgw-admin` (no S3 key) |

radosgw-admin has no command for object lock or lifecycle configuration,
and buckets are only created through S3, so the first three need an
operator S3 key. NK holds **no long-lived system key anywhere** (not in its
database, not on the master, not on nodes):

1. per operator operation, the Ceph node creates a fresh system user with
   `radosgw-admin user create --uid nk-op-<random> --system` (through
   `cephadm shell`, output into a one-time 0600 file as for tenant keys,
   never on stdout / journald);
2. the key lives only in process memory (or a 0600 tmpfs file) on that node
   for that one operation; it never enters job envelopes, job output, logs
   or argv;
3. right after the operation, also on failure: `radosgw-admin user rm --uid
   nk-op-<random>`; on the next start NK removes any leftover `nk-op-*`
   user;
4. if the key leaks during its lifetime anyway, the allowlists above apply:
   it can read buckets and objects, create new lock buckets, and, in the
   bucket owner's name only, raise N up to the cluster cap, extend locks
   within N and replace the bin-cleaning lifecycle rules (the rule that
   empties the bin stays, within the cap). It cannot delete, shorten,
   unlock, rewrite or hide locked data, write data into a lock bucket,
   plant a lock longer than `rgw_nk_objlock_max_days`, turn object lock on
   for an existing bucket, remove a lock bucket's lifecycle configuration,
   read users' secret keys through the admin API, or leave IAM roles,
   policies, users, OIDC providers, topics or STS credentials behind.

## Build / tests

- Unit tests: `unittest_rgw_objlock_bin`.
- Images: `localhost/ceph-nk:v20.2.4-nkN` (built on the build host, not
  committed here).
