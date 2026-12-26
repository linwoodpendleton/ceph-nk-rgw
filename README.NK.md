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
| any | `GET /admin/user` (info, `?list`, `?quota`) |
| any | `GET /admin/bucket` (info, stats, list, `?policy`); **not** `?index` (check / fix) |
| any | `GET /admin/metadata` (list, `?key=`, `?myself`) |
| multisite only | `GET /admin/log`, `GET /admin/config`, `GET /admin/realm`, `GET /admin/realm/period` |
| multisite only | `POST /admin/log` (mdlog lock / unlock, notify) |

"Multisite" = the zone has a connection to another zone in its zonegroup or
to another zonegroup in its period. NK clusters are single site, so the sync
endpoints are refused there.

Everything else is refused, for every key: every PUT / POST / DELETE (user
create / modify / rm, keys, subusers, caps, quota, link / unlink, bucket rm,
`?object`, `?sync`, ratelimit set, metadata put / rm, account create / modify
/ rm, usage trim, log trim, period push), `HEAD` / `OPTIONS`, and any
resource added upstream later until it is reviewed.

NodeKeeper makes no admin REST calls: it manages users, keys, quota and
stats with `radosgw-admin` and uses S3 (system user with `rgwx-uid`) for
buckets, object lock, lifecycle and versioning. Tools that write through the
admin REST API (e.g. the mgr dashboard's RGW user / bucket management) stop
working; their read views keep working. A multisite secondary that forwards
admin writes to its master is not supported.

Second layer (in case a path bypasses the entry point):

- metadata REST PUT / DELETE: refused for every type
  (`metadata_rest_change_refused()`);
- `RadosBucket::chown()`: refused for object lock buckets
  (`bucket_chown_refused()`; covers link, adopt_user_buckets on
  `account-id`, ...);
- `?link` / `?unlink` / `?index&fix` / bypass-gc / period POST /
  `rgwx-bucket-instance` writes: refused by the per-handler checks of the
  earlier rounds.

## Build / tests

- Unit tests: `unittest_rgw_objlock_bin`.
- Images: `localhost/ceph-nk:v20.2.4-nkN` (built on the build host, not
  committed here).
