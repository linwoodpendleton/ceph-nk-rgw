# ceph-nk: NodeKeeper's RGW patches (object lock recycle bin)

[中文](#中文) | [English](#english) | [Technical reference](#technical-reference)

## 中文

### 这是什么

ceph-nk 是 [Ceph](https://github.com/ceph/ceph) v20.2.4 的一个分支,只改了对象存储网关 RGW(`radosgw` / `radosgw-admin`,
以及放配置项的 `libceph-common`)。它给开了**对象锁**的桶加一个「回收站」:文件被覆盖或删除时,旧版本立刻以 COMPLIANCE
模式锁住「桶的默认保留天数」那么久。这样即使租户的 S3 钥匙、运维用的 system 钥匙泄露了,攻击者也删不掉、改不掉、藏不起
这段时间里的数据(防勒索)。只有集群 root(本机的 `radosgw-admin`)能强制删除。

[NodeKeeper](https://www.host.mw/) 的「防删除 / 防勒索」存储桶就跑在这个补丁版 RGW 上。补丁不依赖 NodeKeeper,任何
单站点 Ceph 集群都能用;MON / OSD / MGR 继续用官方镜像,只换 RGW 守护进程的镜像。

### 改了什么(摘要)

- **回收站锁**:开了对象锁并设了默认保留天数 N 的桶里,任何让某个版本「变成旧版本」的操作(删除标记、覆盖、复制、分片上传完成、
  POST 上传、生命周期过期)都会先把那个版本锁到 max(原锁, 现在 + N 天),再照常执行。
- **谁都不能调低 N**;客户端自己带的锁不能超过 N;租户不能改或删生命周期、版本控制、锁规则;对象锁只能在建桶时打开。
- **锁炸弹**:N 和 system 请求设的锁都有集群上限 `rgw_nk_objlock_max_days`(默认 3650 天,只有集群 root 能改)。
- **管理 REST API 是白名单**:能改指向、别名、隐藏、改主人、清空桶的写操作一律拒绝;`GET /admin/user` 一律拒绝,
  单站点集群上 `GET /admin/metadata` 也拒绝(它们会返回用户的密钥)。
- **system 请求是白名单**:对对象锁桶只能读,以及以桶主人的身份(`rgwx-uid` = 桶主人)做几件运维设置(调高 N、
  保留回收站清理规则的生命周期、延长锁);不能写数据、不能删生命周期、不能写 IAM / STS / SNS。
- **RADOS 层兜底**:对象锁桶里已存在的版本不会被再写一次。
- 另有两个对上游的通用修复:`x-amz-confirm-remove-self-bucket-access` 标记落盘;上传时带对象锁头要检查
  `s3:PutObjectRetention` / `s3:PutObjectLegalHold` 权限。
- **代价**:不再支持经管理 REST API 写用户 / 桶(仪表盘里 RGW 的用户管理页面打不开,桶页面照常);对象锁桶不支持多站点同步。

详细的行为和理由见下面英文的 [Technical reference](#technical-reference)。代码注释里的 `review <编号>` 指 NodeKeeper
内部审查记录的编号(未公开)。单元测试:`src/test/rgw/test_rgw_objlock_bin.cc`。

### 怎么编译

用官方 v20.2.4 镜像本身做编译环境,编出来的程序和镜像里的库完全对得上:

1. 起一个编译容器:`podman run -it -v $PWD:/work quay.io/ceph/ceph@sha256:6bb1c8a42fbc0bf87938946990b65174466997bc11c31eb5a323225a779fd8f9 bash`
   (`$PWD` 是本仓库的检出)。
2. 在容器里装编译依赖:启用 CRB 和 EPEL,`dnf builddep` 按 `ceph.spec`(由 `ceph.spec.in` 生成,或用上游的
   `ceph-20.2.4-0.el9.src.rpm`)装;`libarrow` / `parquet-libs` 要用和镜像里一致的 9.0.0 版本(Fedora koji 的 `9.0.0-15.el9`)。
3. 按 `ceph.spec` 的 `%build` 参数配置 CMake(RelWithDebInfo,`gcc-toolset-13`),然后
   `make radosgw radosgw-admin unittest_rgw_objlock_bin`,再跑 `./bin/unittest_rgw_objlock_bin`。
4. 打镜像层:`strip` 三个文件,`chrpath -r /usr/lib64/ceph`,然后

   ```dockerfile
   FROM quay.io/ceph/ceph@sha256:6bb1c8a42fbc0bf87938946990b65174466997bc11c31eb5a323225a779fd8f9
   COPY --chmod=0755 radosgw /usr/bin/radosgw
   COPY --chmod=0755 radosgw-admin /usr/bin/radosgw-admin
   COPY --chmod=0755 libceph-common.so.2 /usr/lib64/ceph/libceph-common.so.2
   ```

   建成 `localhost/ceph-nk:v20.2.4-nkN`。

### NodeKeeper 怎么用它

- NodeKeeper 在 <https://www.host.mw/downloads/ceph-nk-rgw/> 提供编好的补丁层分发包(补丁层 + `SHA256SUMS` + 中英说明
  + `install-layer.sh`)。管理员在每台网关主机上运行 `install-layer.sh`(核对 sha256 后以官方镜像为底建本地镜像),
  然后在 NodeKeeper 面板里一次换一台网关(`ceph config set client.rgw.<守护进程> container_image ...` + `ceph orch daemon redeploy`),
  没起来的自动改回;回滚同样一次一台。也可以照分发包的 README 手工换。
- NodeKeeper 把每个补丁版本的底镜像摘要和三个文件的 sha256 钉在代码里,只认钉住的版本。
- NodeKeeper 不长期持有任何 system 钥匙:每次运维操作在 Ceph 节点上用 `radosgw-admin` 现建一个临时 system 用户,
  只在内存 / 0600 tmpfs 里用,用完(含失败)立刻删;用户、钥匙、配额、统计都走 `radosgw-admin`,不调管理 REST API。
- 网关没换成补丁版时,NodeKeeper 的续锁扫描自动打开作为兜底。

### 版本

| 版本 | 源码提交 | 镜像里三个文件的 sha256 | 补丁层 sha256 |
|---|---|---|---|
| v20.2.4-nk11(当前) | `a1eb1103578`(编译时用的内部提交 `a00a8127d8b` 源码与它完全相同,只差本文件;镜像标签 `io.nodekeeper.ceph.patch.source` 里写的是内部编号) | `radosgw` `9ce842e2e96c47f27fce64c7b693d14c865c0df0f3c07dea7b84b1c0611af490`<br>`radosgw-admin` `2b318eee2b821041ecb4cc28b25cecce6ae221ca1d1acbe5e9fa5d5c0c8c47c3`<br>`libceph-common.so.2` `8e050052a08b1eebbe58a3e827882c6a4f5702216af76b5420a99a18f39ee53d` | `1efb2454ddd5c40362d081213127fbe857fb34e434b2cc873e2ee9b8fb5b5157` |

nk10 及更早的版本有已修的漏洞,不再提供。

### 许可证

和 Ceph 一样:LGPL-2.1 或 LGPL-3(见 `COPYING`、`COPYING-LGPL2.1`、`COPYING-LGPL3`;个别文件按 `COPYING` 里写的许可)。
本分支的改动沿用同一许可证。上游的许可文件原样保留,没有改动。

### 安全问题

本分支补丁里的安全问题请经 NodeKeeper 官网(<https://www.host.mw/>)联系我们;Ceph 上游的问题请按上游的 `SECURITY.md` 报告。

## English

### What this is

ceph-nk is a fork of [Ceph](https://github.com/ceph/ceph) v20.2.4 that only changes the RGW object gateway (`radosgw` /
`radosgw-admin`, plus `libceph-common`, which carries one config option). It adds a **recycle bin** to buckets with
**object lock**: the moment a file is overwritten or deleted, the old version is locked in COMPLIANCE mode for the bucket's
default retention. Even with a tenant's S3 key or an operator's system key stolen, an attacker can't delete, rewrite or hide
the data of that period (ransomware protection). Only the cluster root (the local `radosgw-admin`) can force-delete.

[NodeKeeper](https://www.host.mw/)'s delete / ransomware-protected buckets run on this patched RGW. The patches don't depend
on NodeKeeper and work on any single-site Ceph cluster; MON / OSD / MGR keep the official image, only the RGW daemons switch.

### What changes (summary)

- **Recycle bin lock**: in a bucket with object lock and a default retention of N, anything that makes a version noncurrent
  (delete marker, overwrite, copy, multipart complete, POST upload, lifecycle expiry) first locks that version until
  max(its lock, now + N days), then goes on as before.
- **Nobody can lower N**; locks set by clients can't exceed N; tenants can't change or delete lifecycle, versioning or the
  lock rule; object lock is only turned on when a bucket is created.
- **Lock bombs**: N and locks set by system requests are capped by `rgw_nk_objlock_max_days` (default 3650 days; cluster root only).
- **The admin REST API is an allowlist**: writes that re-point, alias, hide, re-own or purge buckets are refused;
  `GET /admin/user` is refused everywhere and `GET /admin/metadata` on single-site clusters (they return users' secret keys).
- **System requests are an allowlist**: on an object lock bucket they may read, and in the bucket owner's name
  (`rgwx-uid` = owner) change a few operator settings (raise N, lifecycle that keeps the bin-cleaning rule, extend locks);
  no data writes, no lifecycle deletion, no IAM / STS / SNS writes.
- **RADOS-layer backstop**: an existing version of an object lock bucket is never written again.
- Two general upstream fixes: `x-amz-confirm-remove-self-bucket-access` is persisted; lock headers on uploads require
  `s3:PutObjectRetention` / `s3:PutObjectLegalHold`.
- **Cost**: admin REST writes of users / buckets are gone (the dashboard's RGW user pages stop working, bucket pages keep
  working); multisite is not supported for object lock buckets.

Behaviour and reasons in detail: [Technical reference](#technical-reference) below. `review <number>` in code comments refers
to NodeKeeper's internal review records (not public). Unit tests: `src/test/rgw/test_rgw_objlock_bin.cc`.

### How to build

Use the official v20.2.4 image itself as the build environment, so the binaries match the libraries in the image:

1. Start a build container: `podman run -it -v $PWD:/work quay.io/ceph/ceph@sha256:6bb1c8a42fbc0bf87938946990b65174466997bc11c31eb5a323225a779fd8f9 bash`
   (`$PWD` = a checkout of this repository).
2. Install the build dependencies in it: enable CRB and EPEL, then `dnf builddep` with `ceph.spec` (generated from
   `ceph.spec.in`, or upstream's `ceph-20.2.4-0.el9.src.rpm`); `libarrow` / `parquet-libs` must be the 9.0.0 the image
   ships (`9.0.0-15.el9` from Fedora koji).
3. Configure CMake with the `%build` options of `ceph.spec` (RelWithDebInfo, `gcc-toolset-13`), then
   `make radosgw radosgw-admin unittest_rgw_objlock_bin` and run `./bin/unittest_rgw_objlock_bin`.
4. Build the image layer: `strip` the three files, `chrpath -r /usr/lib64/ceph`, then use the Containerfile shown in the
   Chinese section above to build `localhost/ceph-nk:v20.2.4-nkN`.

### How NodeKeeper uses it

- NodeKeeper ships the built patch layer at <https://www.host.mw/downloads/ceph-nk-rgw/> (layer + `SHA256SUMS` +
  zh / en README + `install-layer.sh`). An administrator runs `install-layer.sh` on every gateway host (it checks the
  sha256 and builds the local image on top of the official one), then switches one gateway at a time from the NodeKeeper
  panel (`ceph config set client.rgw.<daemon> container_image ...` + `ceph orch daemon redeploy`); a gateway that doesn't
  come up is put back. Rollback works the same way. The pack's README also describes doing it by hand.
- NodeKeeper pins, per patch version, the base image digest and the sha256 of the three files, and only accepts those.
- NodeKeeper holds no long-lived system key: for each operator action the Ceph node creates a temporary system user with
  `radosgw-admin`, keeps its key only in memory / a 0600 tmpfs file and removes the user right after (also on failure);
  users, keys, quota and stats go through `radosgw-admin`, never the admin REST API.
- While a gateway isn't patched, NodeKeeper's lock renewal scan turns itself on as a fallback.

### Versions

v20.2.4-nk11 (current): source commit `a1eb1103578` (the internal commit `a00a8127d8b` it was built from has the same source and differs only in this file; the image label `io.nodekeeper.ceph.patch.source` carries the internal id). File and layer sha256: see the table in the Chinese section. nk10 and older have fixed holes and are no longer offered.

### License

Same as Ceph: LGPL-2.1 or LGPL-3 (see `COPYING`, `COPYING-LGPL2.1`, `COPYING-LGPL3`; some files carry the licenses listed
in `COPYING`). The changes in this fork are under the same licenses. Upstream's license files are kept unchanged.

### Security issues

Report issues in this fork's patches to NodeKeeper (<https://www.host.mw/>); report upstream Ceph issues as upstream's
`SECURITY.md` says.

## Technical reference

NK = NodeKeeper. The sections below describe the current behaviour of the patches.

### Threat model

A compromised key below the cluster root (a tenant's S3 / Swift key, a key
with admin caps, an `--admin` user, a system user) must not be able to
destroy, hide, alias, rename, re-own or unlock the data in an object lock
bucket. Only the cluster root's (patched) `radosgw-admin` may force-delete.
Everything that reaches the `radosgw` daemon over the network is below the
cluster root; `radosgw-admin` sets `rgw::objlock_bin::set_admin_tool()` and is
never refused by these patches.

### Object lock buckets (summary)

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

### Admin REST API: allowlist at the entry point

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

### System requests (review 8085640514): allowlists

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

### Lock bombs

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

### NodeKeeper: what it needs, and the operator key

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

