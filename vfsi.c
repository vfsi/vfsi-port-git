#include "git-compat-util.h"
#include "abspath.h"
#include "gettext.h"
#include "hex.h"
#include "object-file.h"
#include "odb/source-files.h"
#include "odb/source-loose.h"
#include "strbuf.h"
#include "strmap.h"
#include "strvec.h"
#include "thread-utils.h"
#include "git-vfsi.h"
#include <vfsi.h>
#include <vfsi_dynamic.h>
#include <vfsi_posix.h>
#include "contrib/vfsi/object-identity.h"

#ifndef VFSI_DYNAMIC_LISTING_VALIDATION
/* SDK 0.3.43 and earlier. */
static int vfsi_validate_listing(const struct vfsi_listing_result *result, size_t received)
{
	return result->completion == VFSI_LISTING_COMPLETE && result->delivered == received ? 0 : EIO;
}
#endif

static const char *vfsi_impl(void)
{
	const char *impl = getenv("VFSI_IMPL");
	return impl && !strcmp(impl, "dummy") ? "local" : impl;
}

#if defined(VFSI_DIRECTORY_CURSOR_IDS_VERSION) && !defined(VFSI_DYNAMIC_DIRECTORY_HELPERS)
/* Compatibility with earlier ABI-v3 headers. */
static int vfsi_has_directory_cursors_with_ids(const vfsi_dynamic_api *api)
{
	return api->listdirs_from_cursors_with_ids && api->dir_cursor_free;
}

static void vfsi_free_cursors(const vfsi_dynamic_api *api,
			      struct vfsi_dir_cursor **seeds, size_t count)
{
	if (api->dir_cursor_free)
		for (size_t i = 0; i < count; i++)
			api->dir_cursor_free(seeds[i]);
}
#endif

#if VFSI_ABI_VERSION != 3
#error "Git VFSI support requires VFSI C ABI v3"
#endif

#include <dlfcn.h>

enum vfsi_loader_state {
	VFSI_LOADER_UNINITIALIZED,
	VFSI_LOADER_AVAILABLE,
	VFSI_LOADER_UNAVAILABLE,
};

static struct {
	vfsi_dynamic_api bindings;
	enum vfsi_loader_state loader_state;
	pthread_mutex_t mutex;
	struct vfsi_identity_map identity_map;
} vfsi_runtime = {
#if HAVE_THREADS
	.mutex = PTHREAD_MUTEX_INITIALIZER,
#else
	.mutex = 0,
#endif
};

enum {
	VFSI_NF4DIR = 2,
	VFSI_NF4REG = 1,
	VFSI_NF4LNK = 5
};

struct vfsi_object {
	char *display_path;
	const char *name;
	char *real_path; /* aliases display_path for canonical operands */
	struct vfsi_attrs attrs;
	struct vfsi_object_id identity;
	unsigned char *data;
	size_t data_len;
};

#define VFSI_FANOUT_BATCH 24

struct vfsi_object_bucket {
	size_t *indices;
	size_t nr, alloc;
};

struct vfsi_source_context {
	struct vfsi_fs *fs;
	char *connection_key;
	char *explicit_mount;
	struct vfsi_object *objects;
	size_t objects_nr;
	size_t objects_cap;
	struct strmap objects_by_path;
	struct vfsi_object_bucket buckets[VFSI_FANOUT_BATCH];
	size_t data_bytes;
	size_t data_limit;
	pthread_mutex_t mutex;
	int traversal_active;
};

static int vfsi_prefetch_enabled(void)
{
	const char *value = getenv("VFSI_PREFETCH_OBJECTS");

	return value && *value && strcmp(value, "0");
}

static void vfsi_clear_objects(struct vfsi_source_context *ctx)
{
	size_t i;
	for (i = 0; i < ARRAY_SIZE(ctx->buckets); i++)
		free(ctx->buckets[i].indices);
	memset(ctx->buckets, 0, sizeof(ctx->buckets));
	strmap_clear(&ctx->objects_by_path, 0);
	for (i = 0; i < ctx->objects_nr; i++) {
		if (ctx->objects[i].real_path != ctx->objects[i].display_path)
			free(ctx->objects[i].real_path);
		free(ctx->objects[i].display_path);
		free(ctx->objects[i].data);
	}
	ctx->objects_nr = 0;
	ctx->data_bytes = 0;
}

static struct odb_source_loose *vfsi_loose_source(struct odb_source *source)
{
	if (!source)
		return NULL;
	if (source->type == ODB_SOURCE_FILES) {
		struct odb_files_dir *dir = odb_source_files_downcast(source)->dirs;
		return dir ? dir->loose : NULL;
	}
	if (source->type == ODB_SOURCE_LOOSE)
		return odb_source_loose_downcast(source);
	return NULL;
}

static struct vfsi_source_context *vfsi_source_context(struct odb_source *source,
							int create)
{
	struct odb_source_loose *loose = vfsi_loose_source(source);
	struct vfsi_source_context *ctx;

	if (!loose)
		return NULL;
	pthread_mutex_lock(&vfsi_runtime.mutex);
	ctx = loose->vfsi;
	if (!ctx && create) {
		CALLOC_ARRAY(ctx, 1);
		/* Object paths outlive the index; clear it before freeing objects. */
		strmap_init_with_options(&ctx->objects_by_path, NULL, 0);
		if (init_recursive_mutex(&ctx->mutex))
			die_errno(_("vfsi: cannot initialize source mutex"));
		loose->vfsi = ctx;
	}
	pthread_mutex_unlock(&vfsi_runtime.mutex);
	return ctx;
}

void vfsi_source_invalidate(struct odb_source *source)
{
	struct vfsi_source_context *ctx = vfsi_source_context(source, 0);

	if (!ctx)
		return;
	pthread_mutex_lock(&ctx->mutex);
	/* Callback replay owns a stable snapshot and clears it before returning. */
	if (!ctx->traversal_active)
		vfsi_clear_objects(ctx);
	pthread_mutex_unlock(&ctx->mutex);
}

static void vfsi_close_connection(struct vfsi_source_context *ctx)
{
	if (ctx->fs && vfsi_runtime.bindings.free)
		vfsi_runtime.bindings.free(ctx->fs);
	ctx->fs = NULL;
	FREE_AND_NULL(ctx->connection_key);
	FREE_AND_NULL(ctx->explicit_mount);
}

void vfsi_source_close(struct odb_source *source)
{
	struct vfsi_source_context *ctx = vfsi_source_context(source, 0);

	if (!ctx)
		return;
	pthread_mutex_lock(&ctx->mutex);
	vfsi_clear_objects(ctx);
	vfsi_close_connection(ctx);
	pthread_mutex_unlock(&ctx->mutex);
}

void vfsi_source_release(struct odb_source *source)
{
	struct odb_source_loose *loose = vfsi_loose_source(source);
	struct vfsi_source_context *ctx;

	if (!loose || !loose->vfsi)
		return;
	ctx = loose->vfsi;
	vfsi_source_close(source);
	free(ctx->objects);
	pthread_mutex_destroy(&ctx->mutex);
	free(ctx);
	loose->vfsi = NULL;
}

static int load_vfsi_bindings(const char *library)
{
	vfsi_dynamic_api candidate = { 0 };
	int result;

	pthread_mutex_lock(&vfsi_runtime.mutex);
	if (vfsi_runtime.loader_state == VFSI_LOADER_AVAILABLE) {
		result = 1;
		goto out;
	}
	if (vfsi_runtime.loader_state == VFSI_LOADER_UNAVAILABLE) {
		result = 0;
		goto out;
	}

	candidate.handle = dlopen(library, RTLD_NOW | RTLD_LOCAL);
	if (!candidate.handle) {
		warning(_("vfsi: cannot load %s: %s"), library, dlerror());
		goto unavailable;
	}
	if (vfsi_dynamic_load(&candidate, candidate.handle) ||
	    !candidate.listdir || !candidate.listdirs)
		goto unavailable;

	vfsi_runtime.bindings = candidate;
	vfsi_runtime.loader_state = VFSI_LOADER_AVAILABLE;
	result = 1;
	goto out;

unavailable:
	if (candidate.handle)
		dlclose(candidate.handle);
	vfsi_runtime.loader_state = VFSI_LOADER_UNAVAILABLE;
	result = 0;
out:
	pthread_mutex_unlock(&vfsi_runtime.mutex);
	return result;
}

struct vfsi_mount {
	char *mountpoint;
	char *host;
	char *export_root;
};

static void vfsi_mount_clear(struct vfsi_mount *mount)
{
	free(mount->mountpoint);
	free(mount->host);
	free(mount->export_root);
	memset(mount, 0, sizeof(*mount));
}

static void collect_mount(const char *host, const char *export_root, const char *point, void *data)
{
	struct vfsi_mount *mount = data;
	vfsi_mount_clear(mount);
	mount->host = xstrdup(host);
	mount->export_root = xstrdup(export_root);
	mount->mountpoint = xstrdup(point);
}

static int vfsi_mount_for(const char *path, struct vfsi_mount *result)
{
	if (!vfsi_runtime.bindings.nfs_mount_info ||
		vfsi_runtime.bindings.nfs_mount_info(path, collect_mount, result))
		return 0;
	if (!result->host || !result->export_root || !result->mountpoint) {
		vfsi_mount_clear(result);
		return 0;
	}
	return 1;
}

/* Reuse only the same source namespace, credentials, and explicit settings.
 * Object snapshots are still cleared independently at each traversal boundary. */
static char *vfsi_connection_key(const char *path)
{
    struct strbuf key = STRBUF_INIT;
    struct stat st;
    gid_t *groups;
    int count, i;
    size_t setting;
    const char *settings[] = { "VFSI_IMPL", "VFSI_HOST", "VFSI_EXPORT", "VFSI_MOUNT", "VFSI_ROOT" };
    if (stat(path, &st) || (count = getgroups(0, NULL)) < 0)
	return NULL;
    CALLOC_ARRAY(groups, count ? count : 1);
    if (getgroups(count, groups) != count) { free(groups); return NULL; }
    strbuf_addf(&key, "%s:%"PRIuMAX":%"PRIuMAX":%"PRIuMAX":%"PRIuMAX, path,
	(uintmax_t)st.st_dev, (uintmax_t)st.st_ino, (uintmax_t)geteuid(), (uintmax_t)getegid());
    for (i = 0; i < count; i++) strbuf_addf(&key, ":%"PRIuMAX, (uintmax_t)groups[i]);
    free(groups);
    for (setting = 0; setting < ARRAY_SIZE(settings); setting++) {
	const char *value = getenv(settings[setting]);
	strbuf_addf(&key, ":%zu:", value ? strlen(value) : 0);
	if (value) strbuf_addstr(&key, value);
    }
    return strbuf_detach(&key, NULL);
}

#ifdef __linux__
static int vfsi_path_under(const char *path, const char *root)
{
	const char *suffix;

	return !strcmp(root, "/") ||
		(skip_prefix(path, root, &suffix) && (!*suffix || *suffix == '/'));
}

static int vfsi_decode_mountpoint(char *path)
{
	const char *src = path;
	char *dest = path;

	while (*src) {
		if (*src != '\\') {
			*dest++ = *src++;
			continue;
		}
		if (skip_prefix(src, "\\040", &src))
			*dest++ = ' ';
		else if (skip_prefix(src, "\\011", &src))
			*dest++ = '\t';
		else if (skip_prefix(src, "\\012", &src))
			*dest++ = '\n';
		else if (skip_prefix(src, "\\134", &src))
			*dest++ = '\\';
		else
			return 0;
	}
	*dest = '\0';
	return *path == '/';
}
#endif

/* The explicit SDK opener does not check the kernel mount namespace. */
static int vfsi_explicit_mount_safe(const char *objects, const char *mount)
{
#ifdef __linux__
	struct strbuf root = STRBUF_INIT, line = STRBUF_INIT;
	FILE *table = NULL;
	int safe = 0, covered = 0;

	if (!strbuf_realpath(&root, mount, 0) || strcmp(root.buf, mount) ||
	    !vfsi_path_under(objects, root.buf))
		goto out;

	table = fopen("/proc/self/mountinfo", "r");
	if (!table)
		goto out;

	while (strbuf_getline_lf(&line, table) != EOF) {
		char *point = line.buf, *end;
		int i;

		/* The mount point follows four space-delimited fields. */
		for (i = 0; i < 4; i++) {
			end = strchr(point, ' ');
			if (!end)
				goto out;
			point = end + 1;
		}
		end = strchr(point, ' ');
		if (!end)
			goto out;
		*end = '\0';
		if (!vfsi_decode_mountpoint(point))
			goto out;
		if (vfsi_path_under(root.buf, point))
			covered = 1;
		else if (vfsi_path_under(point, objects) ||
			 vfsi_path_under(objects, point))
			goto out;
	}
	safe = covered && feof(table) && !ferror(table);
out:
	if (table)
		fclose(table);
	strbuf_release(&root);
	strbuf_release(&line);
	return safe;
#else
	(void)objects;
	(void)mount;
	return 0;
#endif
}

/* Return zero for POSIX fallback; initialization has not run any callbacks. */
static int open_vfsi(struct vfsi_source_context *ctx, const char *objects_path)
{
	vfsi_dynamic_api *b = &vfsi_runtime.bindings;
	const char *impl = vfsi_impl();
	const char *library = getenv("VFSI_LIBRARY");
	struct vfsi_mount mount = { 0 };
	const char *host_override;
	const char *export_override;
	const char *mount_override;
	const char *local_root;
	const char *local_mount;
	int rc;
	char *key;

	if (!impl || !strcmp(impl, "off") || !library || !*library)
		return 0;
	if (strcmp(impl, "nfs") && strcmp(impl, "local"))
		return 0;

	if (!load_vfsi_bindings(library))
		return 0;

	key = vfsi_connection_key(objects_path);
	if (!key) return 0;
	if (ctx->fs && ctx->connection_key && !strcmp(key, ctx->connection_key)) {
		int safe = !strcmp(impl, "local");

		if (ctx->explicit_mount)
			safe = vfsi_explicit_mount_safe(objects_path, ctx->explicit_mount);
		else if (!safe)
			safe = vfsi_mount_for(objects_path, &mount);
		vfsi_mount_clear(&mount);
		if (safe) {
			free(key);
			return 1;
		}
	}
	vfsi_close_connection(ctx);
	ctx->connection_key = key;
	if (!strcmp(impl, "local")) {
		local_root = getenv("VFSI_ROOT");
		local_mount = getenv("VFSI_MOUNT");
		if (!b->dummy_open_mount || !local_root || !local_mount)
			return 0;
		rc = b->dummy_open_mount(local_root, local_mount, &ctx->fs);
	} else {
		host_override = getenv("VFSI_HOST");
		export_override = getenv("VFSI_EXPORT");
		mount_override = getenv("VFSI_MOUNT");
		if (!host_override && !export_override && !mount_override) {
			/* Default discovery inherits security and rejects covering mounts.
			 * An old adapter cannot do that safely: keep Git's POSIX path. */
			if (!b->nfs_from_mount)
				return 0;
			rc = b->nfs_from_mount(objects_path, &ctx->fs);
			if (!rc && getenv("VFSI_TRACE")) fprintf(stderr, "vfsi: connected\n");
			return rc ? 0 : 1;
		}
		if (!b->nfs_open_mount_export) return 0;
		if (!vfsi_mount_for(objects_path, &mount)) {
			if (!mount_override || !export_override)
				return 0;
			mount.mountpoint = xstrdup(mount_override);
			mount.export_root = xstrdup(export_override);
			mount.host = xstrdup(host_override ? host_override : "127.0.0.1");
		}
		if (host_override) {
			free(mount.host);
			mount.host = xstrdup(host_override);
		}
		if (export_override) {
			free(mount.export_root);
			mount.export_root = xstrdup(export_override);
		}
		if (mount_override) {
			free(mount.mountpoint);
			mount.mountpoint = xstrdup(mount_override);
		}
		if (!vfsi_explicit_mount_safe(objects_path, mount.mountpoint)) {
			vfsi_mount_clear(&mount);
			return 0;
		}
		rc = b->nfs_open_mount_export(mount.host, mount.export_root,
					      mount.mountpoint, &ctx->fs);
		if (!rc)
			ctx->explicit_mount = xstrdup(mount.mountpoint);
		vfsi_mount_clear(&mount);
	}
	if (rc) {
		warning(_("vfsi: open failed: %d"), rc);
		return 0;
	}
	if (getenv("VFSI_TRACE")) fprintf(stderr, "vfsi: connected\n");
	return 1;
}

struct vfsi_walk {
	struct vfsi_source_context *ctx;
	const struct git_hash_algo *algop;
	each_loose_object_fn *obj_cb;
	each_loose_cruft_fn *cruft_cb;
	each_loose_subdir_fn *subdir_cb;
	void *data;
	unsigned char present[256];
	const char *display_root;
	const char **ordered_display_dirs;
	size_t batch_count;
	size_t root_rows;
	int root_rejected;
	int names_only;
#ifdef VFSI_DIRECTORY_CURSOR_IDS_VERSION
	struct vfsi_dir_cursor *seeds[256];
#endif
};

static int vfsi_attrs_valid(const struct vfsi_attrs *attrs)
{
	return attrs && attrs->abi_version == VFSI_ABI_VERSION &&
		attrs->struct_size >= sizeof(*attrs);
}

static int is_hexpair(const char *s)
{
	return s[0] && s[1] && s[2] == '\0' &&
	       strchr("0123456789abcdef", s[0]) &&
	       strchr("0123456789abcdef", s[1]);
}

/* Fanout names have already passed is_hexpair(). */
static unsigned fanout_number(const char *name)
{
	return (hexval_table[(unsigned char)name[0]] << 4) |
		hexval_table[(unsigned char)name[1]];
}

static bool collect_subdir_cb(const char *name, const struct vfsi_attrs *attrs,
			      void *userdata)
{
	struct vfsi_walk *walk = userdata;

	walk->root_rows++;
	if (name && !is_hexpair(name))
		return true;
	/* Git's native fanout scan follows directory symlinks and reports
	 * errors for other non-directory fanouts. Leave those to it. */
	if (!name || !vfsi_attrs_valid(attrs) || attrs->ftype != VFSI_NF4DIR) {
		walk->root_rejected = 1;
		return false;
	}
	if (walk->present[fanout_number(name)]) {
		walk->root_rejected = 1;
		return false;
	}
	walk->present[fanout_number(name)] = 1;
	return true;
}

#ifdef VFSI_DIRECTORY_CURSOR_IDS_VERSION
static bool collect_subdir_cursor_cb(size_t index, const char *dir, const char *name,
				     const struct vfsi_attrs *attrs,
				     const struct vfsi_object_id *id,
				     struct vfsi_dir_cursor *child, void *userdata)
{
	struct vfsi_walk *walk = userdata;
	int ok = index == 0 && dir && id && collect_subdir_cb(name, attrs, userdata);
	if (ok && is_hexpair(name))
		walk->seeds[fanout_number(name)] = child;
	else
		vfsi_runtime.bindings.dir_cursor_free(child);
	return ok;
}

static bool loose_entry_cursor_ids_cb(size_t index, const char *dir, const char *name,
				     const struct vfsi_attrs *attrs,
				     const struct vfsi_object_id *id,
				     struct vfsi_dir_cursor *child, void *userdata);
#endif

static int process_loose_entry(struct vfsi_walk *walk, unsigned nr,
			       const char *name, const char *path)
{
	struct object_id oid;
	const struct git_hash_algo *algop = walk->algop;

	/* The listing callback has already filtered dot entries. */
	if (strlen(name) != algop->hexsz - 2 ||
	    hex_to_bytes(oid.hash + 1, name, algop->rawsz - 1))
		return walk->cruft_cb ? walk->cruft_cb(name, path, walk->data) : 0;
	oid.hash[0] = nr;
	oid_set_algo(&oid, algop);
	memset(oid.hash + algop->rawsz, 0, GIT_MAX_RAWSZ - algop->rawsz);
	return walk->obj_cb ? walk->obj_cb(&oid, path, walk->data) : 0;
}

static void vfsi_object_add(struct vfsi_walk *walk, size_t slot,
			    const char *real_dir, const char *name,
			    const struct vfsi_attrs *attrs)
{
	struct vfsi_source_context *ctx = walk->ctx;
	struct vfsi_object_bucket *bucket = &ctx->buckets[slot];
	const char *display_dir = walk->ordered_display_dirs[slot];
	char *display_path = xstrfmt("%s/%s", display_dir, name);
	struct vfsi_object *obj;
	size_t index = ctx->objects_nr;
	void *index_value;

	ALLOC_GROW(ctx->objects, ctx->objects_nr + 1, ctx->objects_cap);
	obj = &ctx->objects[ctx->objects_nr++];
	memset(obj, 0, sizeof(*obj));
	obj->display_path = display_path;
	obj->name = strrchr(obj->display_path, '/') + 1;
	if (!walk->names_only) {
		obj->real_path = !strcmp(display_dir, real_dir) ? display_path :
			xstrfmt("%s/%s", real_dir, name);
		obj->attrs = *attrs;
		index_value = (void *)(uintptr_t)(index + 1);
		strmap_put(&ctx->objects_by_path, obj->display_path, index_value);
		if (obj->real_path != display_path)
			strmap_put(&ctx->objects_by_path, obj->real_path, index_value);
	}
	ALLOC_GROW(bucket->indices, bucket->nr + 1, bucket->alloc);
	bucket->indices[bucket->nr++] = index;
}

static bool loose_entry_cb(size_t index, const char *dir, const char *name,
			   const struct vfsi_attrs *attrs,
			   void *userdata)
{
	struct vfsi_walk *walk = userdata;
	if (index >= walk->batch_count || !dir || !name || !vfsi_attrs_valid(attrs))
		return false;
	if (!strcmp(name, ".") || !strcmp(name, ".."))
		return true;
	vfsi_object_add(walk, index, dir, name, attrs);
	return true;
}

#ifdef VFSI_LISTDIR_IDS_VERSION
static bool loose_entry_ids_cb(size_t index, const char *dir, const char *name,
			      const struct vfsi_attrs *attrs,
			      const struct vfsi_object_id *id, void *userdata)
{
	struct vfsi_walk *walk = userdata;
	size_t before = walk->ctx->objects_nr;
	if (!attrs || !vfsi_attrs_valid(attrs) || !id || id->version != VFSI_OBJECT_ID_VERSION ||
		id->struct_size < sizeof(*id) || !id->namespace_id ||
		id->fileid != attrs->fileid)
		return false;
	if (!loose_entry_cb(index, dir, name, attrs, userdata))
		return false;
	if (walk->ctx->objects_nr > before)
		walk->ctx->objects[before].identity = *id;
	return true;
}
#endif

#ifdef VFSI_DIRECTORY_CURSOR_IDS_VERSION
static bool loose_entry_cursor_ids_cb(size_t index, const char *dir, const char *name,
				     const struct vfsi_attrs *attrs,
				     const struct vfsi_object_id *id,
				     struct vfsi_dir_cursor *child, void *userdata)
{
	/* Loose-object scans never descend into object entries. */
	vfsi_runtime.bindings.dir_cursor_free(child);
	return loose_entry_ids_cb(index, dir, name, attrs, id, userdata);
}
#endif

static struct vfsi_object *vfsi_find_object(struct vfsi_source_context *ctx,
					    const char *path)
{
	void *index_value = strmap_get(&ctx->objects_by_path, path);
	size_t index;

	if (!index_value)
		return NULL;
	index = (uintptr_t)index_value - 1;
	if (index >= ctx->objects_nr)
		BUG("vfsi path index is out of bounds");
	return &ctx->objects[index];
}

static bool vfsi_store_object(struct vfsi_source_context *ctx,
			      struct vfsi_object *obj,
			      const unsigned char *data, size_t len)
{
	if (!obj)
		return true;
	if (len > ctx->data_limit - ctx->data_bytes)
		return false;
	free(obj->data);
	obj->data = xmalloc(len ? len : 1);
	memcpy(obj->data, data, len);
	obj->data_len = len;
	ctx->data_bytes += len;
	return true;
}

static bool vfsi_store_read_paths_cb(const char *path, const unsigned char *data,
				    size_t len, void *userdata)
{
	struct vfsi_source_context *ctx = userdata;
	return vfsi_store_object(ctx, vfsi_find_object(ctx, path), data, len);
}

#ifdef VFSI_READ_PATHS_EACH_VERSION
struct vfsi_read_batch {
	struct vfsi_source_context *ctx;
	struct vfsi_object **objects;
	size_t count;
};

static void vfsi_store_indexed(size_t i, const unsigned char *data,
			       size_t len, void *userdata)
{
	struct vfsi_read_batch *batch = userdata;
	if (i < batch->count)
		vfsi_store_object(batch->ctx, batch->objects[i], data, len);
}
#endif

static int vfsi_prefetch_budget(size_t *limit)
{
	const char *setting = getenv("VFSI_PREFETCH_BYTES");
	*limit = 64 * 1024 * 1024;
	if (setting) {
		char *end;
		unsigned long long value;
		if (!*setting || setting[strspn(setting, "0123456789")])
			return -1;
		errno = 0;
		value = strtoull(setting, &end, 10);
		if (errno || *end || value > SIZE_MAX)
			return -1;
		*limit = (size_t)value;
	}

	return 0;
}

static int vfsi_prefetch_object_data(struct vfsi_walk *walk, size_t *remaining)
{
	struct vfsi_source_context *ctx = walk->ctx;
	const char **paths;
	size_t i = 0, planned = 0;
	const size_t capacity = ctx->objects_nr < 4096 ? ctx->objects_nr : 4096;
	int rc = 0;
#ifdef VFSI_READ_PATHS_EACH_VERSION
	struct vfsi_read_batch batch = { .ctx = ctx };
	struct vfsi_result *results = NULL;
	if (capacity && vfsi_runtime.bindings.read_paths_each) {
		ALLOC_ARRAY(batch.objects, capacity);
		ALLOC_ARRAY(results, capacity);
	}
#endif
	ctx->data_limit = *remaining;

	if (!ctx->objects_nr)
		return 0;
	/* Keep only one path batch, even for very large loose-object stores. */
	ALLOC_ARRAY(paths, capacity);
	while (i < ctx->objects_nr) {
		size_t count = 0;

		while (i < ctx->objects_nr && count < capacity) {
			struct vfsi_object *obj = &ctx->objects[i++];
			const char *name = obj->name;
			size_t j, len = strlen(name);
			if (obj->attrs.ftype != VFSI_NF4REG || len != walk->algop->hexsz - 2 ||
			    obj->attrs.size > ctx->data_limit - planned)
				continue;
			for (j = 0; j < len && hexval_table[(unsigned char)name[j]] >= 0; j++) {}
			if (j != len)
				continue;
			planned += obj->attrs.size;
#ifdef VFSI_READ_PATHS_EACH_VERSION
			if (results)
				batch.objects[count] = obj;
#endif
			paths[count++] = obj->real_path;
		}
		if (!count)
			break;
#ifdef VFSI_READ_PATHS_EACH_VERSION
		if (results) {
			struct vfsi_result status;
			batch.count = count;
			status = vfsi_runtime.bindings.read_paths_each(ctx->fs, paths, count,
				ctx->data_limit - ctx->data_bytes, SIZE_MAX,
				vfsi_store_indexed, &batch, results);
			/* Only successes populate the cache. Other objects use ordinary reads. */
			if (status.category != VFSI_ERROR_NONE) {
				rc = EIO;
				break;
			}
			if (getenv("VFSI_TRACE"))
				fprintf(stderr, "vfsi: indexed prefetch count=%zu\n", count);
			continue;
		}
#endif
		rc = vfsi_runtime.bindings.read_paths_with_limit(ctx->fs,
			paths, count,
			ctx->data_limit - ctx->data_bytes, vfsi_store_read_paths_cb, ctx);
		if (rc)
			break;
	}
#ifdef VFSI_READ_PATHS_EACH_VERSION
	free(batch.objects);
	free(results);
#endif
	free(paths);
	*remaining -= ctx->data_bytes;
	return rc;
}

static void vfsi_refresh_object_ids(struct vfsi_source_context *ctx)
{
	size_t start;
	if (!vfsi_runtime.bindings.get_object_idv)
		return;
	for (start = 0; start < ctx->objects_nr; start += 4096) {
		size_t i, count = ctx->objects_nr - start;
		struct vfsi_object_id_op *ops;
		struct vfsi_result *results;
		struct vfsi_result batch;
		if (count > 4096)
			count = 4096;
		CALLOC_ARRAY(ops, count);
		CALLOC_ARRAY(results, count);
		for (i = 0; i < count; i++) {
			struct vfsi_object *obj = &ctx->objects[start + i];
			obj->identity.struct_size = sizeof(obj->identity);
			obj->identity.version = VFSI_OBJECT_ID_VERSION;
			ops[i].path = obj->real_path;
			ops[i].fd = -1;
			ops[i].flags = VFSI_OBJECT_ID_NOFOLLOW;
			ops[i].out = &obj->identity;
			ops[i].attrs = &obj->attrs;
		}
		batch = vfsi_runtime.bindings.get_object_idv(ctx->fs, ops, count, results);
		for (i = 0; i < count; i++)
			if (batch.category != VFSI_ERROR_NONE ||
			    results[i].category != VFSI_ERROR_NONE)
				memset(&ctx->objects[start + i].identity, 0, sizeof(ctx->objects[start + i].identity));
		free(results);
		free(ops);
	}
}

static int vfsi_attrs_to_stat(const struct vfsi_attrs *attrs,
			    const struct vfsi_object_id *id, struct stat *st)
{
	int error;
	if (!attrs || !id || attrs->fileid != id->fileid ||
		vfsi_attrs_stat_fields(attrs, st))
		return 0;
	pthread_mutex_lock(&vfsi_runtime.mutex);
	error = vfsi_identity_stat(&vfsi_runtime.identity_map, id, st);
	pthread_mutex_unlock(&vfsi_runtime.mutex);
	return !error;
}

int vfsi_fill_stat(struct odb_source *source, const char *path, struct stat *st)
{
	struct vfsi_source_context *ctx = vfsi_source_context(source, 0);
	struct vfsi_object *obj;
	int valid;

	if (!ctx)
		return 0;
	pthread_mutex_lock(&ctx->mutex);
	obj = vfsi_find_object(ctx, path);
	if (!obj) {
		pthread_mutex_unlock(&ctx->mutex);
		return 0;
	}
	valid = vfsi_attrs_to_stat(&obj->attrs, &obj->identity, st);
	pthread_mutex_unlock(&ctx->mutex);
	return valid;
}

int vfsi_read_loose_object(struct odb_source *source, const char *path,
			   void **buf, unsigned long *size, struct stat *st)
{
	struct vfsi_source_context *ctx;
	struct vfsi_object *obj;

	if (source && source->type == ODB_SOURCE_FILES) {
		struct odb_files_dir *dir;

		for (dir = odb_source_files_downcast(source)->dirs; dir; dir = dir->next)
			if (vfsi_read_loose_object(&dir->loose->base, path, buf, size, st))
				return 1;
		return 0;
	}
	ctx = vfsi_source_context(source, 0);
	if (!ctx)
		return 0;
	pthread_mutex_lock(&ctx->mutex);
	obj = vfsi_find_object(ctx, path);
	if (!obj || !obj->data) {
		pthread_mutex_unlock(&ctx->mutex);
		return 0;
	}
	if (st && !vfsi_attrs_to_stat(&obj->attrs, &obj->identity, st)) {
		if (getenv("VFSI_TRACE")) fprintf(stderr, "vfsi: cached read metadata unavailable\n");
		pthread_mutex_unlock(&ctx->mutex);
		return 0;
	}
	*buf = obj->data;
	*size = obj->data_len;
	ctx->data_bytes -= obj->data_len;
	obj->data = NULL;
	obj->data_len = 0;
	pthread_mutex_unlock(&ctx->mutex);
	return 1;
}

static int vfsi_connection_failed(int error)
{
	switch (error) {
	/* Some adapter transport failures are returned as generic I/O errors. */
	case EIO:
	case ETIMEDOUT:
	case ECONNABORTED:
	case ECONNREFUSED:
	case ECONNRESET:
	case EHOSTUNREACH:
	case ENETDOWN:
	case ENETRESET:
	case ENETUNREACH:
	case ENOTCONN:
	case EPIPE:
		return 1;
	default:
		return 0;
	}
}

static int vfsi_for_each_loose_file_locked(struct vfsi_source_context *ctx,
					   const char *objects_dir,
					   const struct git_hash_algo *algop,
					   each_loose_object_fn obj_cb,
					   each_loose_cruft_fn cruft_cb,
					   each_loose_subdir_fn subdir_cb,
					   void *data, unsigned int flags, int *result)
{
	struct vfsi_walk walk = {
		.ctx = ctx,
		.names_only = !!(flags & LOOSE_FILES_NAMES_ONLY),
		.algop = algop,
		.obj_cb = obj_cb,
		.cruft_cb = cruft_cb,
		.subdir_cb = subdir_cb,
		.data = data,
	};
	char *real_objects;
	size_t i, start, prefetch_remaining = 0;
	struct strvec paths = STRVEC_INIT, display = STRVEC_INIT;
	const char **dirs, **display_dirs;
	unsigned char fanouts[256];
	size_t nr_fanouts = 0;
	int rc, use_cursors = 0, root_incomplete = 0, reset_connection = 0;
	int prefetch;
	struct vfsi_listing_options options = {
		.max_entries = 200000,
		.max_path_bytes = 64 * 1024 * 1024,
		.attributes = VFSI_ATTR_MODE | VFSI_ATTR_SIZE | VFSI_ATTR_NLINK |
			VFSI_ATTR_FILEID | VFSI_ATTR_BLOCKS | VFSI_ATTR_UID |
			VFSI_ATTR_GID | VFSI_ATTR_ATIME | VFSI_ATTR_MTIME | VFSI_ATTR_CTIME
	};

	*result = 0;
	real_objects = real_pathdup(objects_dir, 0);
	if (!real_objects)
		return 0;
	vfsi_clear_objects(ctx);
	if (strcmp(objects_dir, real_objects))
		walk.display_root = objects_dir;
	rc = open_vfsi(ctx, real_objects);
	if (rc <= 0)
		goto out;
	if (walk.names_only)
		options.attributes = VFSI_ATTR_MODE | VFSI_ATTR_FILEID;
	prefetch = !walk.names_only && !(flags & LOOSE_FILES_METADATA_ONLY) &&
		vfsi_prefetch_enabled() &&
		(vfsi_runtime.bindings.read_paths_with_limit
#ifdef VFSI_READ_PATHS_EACH_VERSION
		 || vfsi_runtime.bindings.read_paths_each
#endif
		);
	if (prefetch && vfsi_prefetch_budget(&prefetch_remaining)) {
		warning(_("vfsi: invalid prefetch budget; using ordinary reads"));
		prefetch = 0;
	}
#ifdef VFSI_DIRECTORY_CURSOR_IDS_VERSION
	use_cursors = vfsi_has_directory_cursors_with_ids(&vfsi_runtime.bindings);
	if (use_cursors) {
		struct vfsi_dir_cursor *cursor = NULL;
		struct vfsi_listing_result listing = { 0 };
		struct vfsi_listing_options root_options = options;
		const char *root = real_objects;

		/* Only the entry type is needed to select fanout directories. */
		root_options.attributes = VFSI_ATTR_MODE;
		rc = vfsi_runtime.bindings.listdirs_from_cursors_with_ids(ctx->fs,
			&root, &cursor, 1, &root_options, collect_subdir_cursor_cb, &walk, &listing);
		vfsi_free_cursors(&vfsi_runtime.bindings, &cursor, 1);
		root_incomplete = vfsi_validate_listing(&listing, walk.root_rows);
	} else
#endif
		rc = vfsi_runtime.bindings.listdir(ctx->fs, real_objects, collect_subdir_cb, &walk);
	reset_connection = vfsi_connection_failed(rc);
	if (rc || root_incomplete || walk.root_rejected) {
		/* Read-only staging has not invoked any Git callbacks. */
		rc = 0;
		goto out;
	}
	/* Git visits the 256 possible fanouts in numeric order. Keep both
	 * path spellings and cursor indices aligned without sorting strings. */
	for (i = 0; i < ARRAY_SIZE(walk.present); i++)
		if (walk.present[i])
			fanouts[nr_fanouts++] = i;

	/* Stage, validate, replay, and release one bounded directory group.
	 * Never replay a completed prefix if a later group's staging fails. */
	for (start = 0; start < nr_fanouts; start += VFSI_FANOUT_BATCH) {
		struct vfsi_listing_result results[VFSI_FANOUT_BATCH] = { { 0 } };
		size_t count = nr_fanouts - start;
		int listed_ids = 0;
		if (count > ARRAY_SIZE(results))
			count = ARRAY_SIZE(results);
		walk.batch_count = count;
		strvec_clear(&paths);
		strvec_clear(&display);
		for (i = 0; i < count; i++) {
			unsigned nr = fanouts[start + i];
			strvec_pushf(&paths, "%s%s%02x", real_objects,
				     ends_with(real_objects, "/") ? "" : "/", nr);
			if (walk.display_root)
				strvec_pushf(&display, "%s%s%02x", objects_dir,
					     ends_with(objects_dir, "/") ? "" : "/", nr);
		}
		dirs = paths.v;
		display_dirs = walk.display_root ? display.v : dirs;
		walk.ordered_display_dirs = display_dirs;
		vfsi_clear_objects(ctx);
#ifdef VFSI_DIRECTORY_CURSOR_IDS_VERSION
		if (use_cursors) {
			struct vfsi_dir_cursor *cursors[VFSI_FANOUT_BATCH] = { NULL };
			for (i = 0; i < count; i++) {
				unsigned nr = fanouts[start + i];
				cursors[i] = walk.seeds[nr];
				walk.seeds[nr] = NULL;
			}
			listed_ids = 1;
			rc = vfsi_runtime.bindings.listdirs_from_cursors_with_ids(ctx->fs,
				dirs, cursors, count, &options,
				loose_entry_cursor_ids_cb, &walk, results);
			vfsi_free_cursors(&vfsi_runtime.bindings, cursors, count);
		} else
#endif
#ifdef VFSI_LISTDIR_IDS_VERSION
		if (vfsi_runtime.bindings.listdirs_with_ids) {
			listed_ids = 1;
			rc = vfsi_runtime.bindings.listdirs_with_ids(ctx->fs, dirs, count,
				&options, loose_entry_ids_cb, &walk, results);
		} else
#endif
			rc = vfsi_runtime.bindings.listdirs(ctx->fs, dirs, count,
				&options, loose_entry_cb, &walk, results);
		reset_connection = vfsi_connection_failed(rc);
		for (i = 0; !rc && i < count; i++)
			rc = vfsi_validate_listing(&results[i], ctx->buckets[i].nr);
		if (rc) {
			struct strbuf path = STRBUF_INIT;
			size_t native_count = reset_connection ? nr_fanouts - start : count;
			vfsi_clear_objects(ctx);
			strbuf_addstr(&path, objects_dir);
			if (getenv("VFSI_TRACE"))
				fprintf(stderr, "vfsi: fanout group fallback start=%zu count=%zu phase=collect errno=%d replay=%s\n",
					start, native_count, rc,
					reset_connection ? "unreplayed-suffix" : "unreplayed-group");
			for (i = 0; i < native_count; i++) {
				unsigned nr = fanouts[start + i];
				*result = for_each_file_in_obj_subdir(nr, &path, algop,
					obj_cb, cruft_cb, subdir_cb, data);
				if (*result)
					break;
			}
			strbuf_release(&path);
			if (*result || reset_connection)
				goto handled;
			continue;
		}
		if (getenv("VFSI_TRACE")) {
			fprintf(stderr, "vfsi: listdirs completed entries=%zu phase=collect application_callbacks=0\n", ctx->objects_nr);
			if (listed_ids)
				fprintf(stderr, "vfsi: listing identities=inline\n");
			if (use_cursors)
				fprintf(stderr, "vfsi: fanout cursors=retained count=%zu\n", count);
		}
		if (!walk.names_only && !listed_ids)
			vfsi_refresh_object_ids(ctx);
		if (prefetch && prefetch_remaining && vfsi_prefetch_object_data(&walk, &prefetch_remaining))
			warning(_("vfsi: object prefetch unavailable; using ordinary reads"));
		for (i = 0; i < count; i++) {
			const char *dir = display_dirs[i];
			size_t j;
			unsigned nr = fanouts[start + i];
			struct vfsi_object_bucket *bucket = &ctx->buckets[i];
			for (j = 0; j < bucket->nr; j++) {
				struct vfsi_object *obj = &ctx->objects[bucket->indices[j]];
				*result = process_loose_entry(&walk, nr, obj->name, obj->display_path);
				if (*result)
					goto handled;
			}
			if (!subdir_cb)
				continue;
			*result = subdir_cb(nr, dir, data);
			if (*result)
				goto handled;
		}
	}
handled:
	rc = 1;
out:
#ifdef VFSI_DIRECTORY_CURSOR_IDS_VERSION
	vfsi_free_cursors(&vfsi_runtime.bindings, walk.seeds, ARRAY_SIZE(walk.seeds));
#endif
	if (reset_connection)
		vfsi_close_connection(ctx);
	strvec_clear(&paths);
	strvec_clear(&display);
	free(real_objects);
	return rc;
}

int vfsi_for_each_loose_file(struct odb_source *source,
			     const char *objects_dir,
			     const struct git_hash_algo *algop,
			     each_loose_object_fn obj_cb,
			     each_loose_cruft_fn cruft_cb,
			     each_loose_subdir_fn subdir_cb,
			     void *data, unsigned int flags, int *result)
{
	const char *impl = vfsi_impl();
	const char *library = getenv("VFSI_LIBRARY");
	struct vfsi_source_context *ctx;
	int rc;

	if (!result)
		BUG("vfsi_for_each_loose_file requires a result pointer");
	if (!impl || (strcmp(impl, "nfs") && strcmp(impl, "local")) ||
	    !library || !*library)
		return 0;
	ctx = vfsi_source_context(source, 1);
	if (!ctx)
		return 0;
	pthread_mutex_lock(&ctx->mutex);
	if (ctx->traversal_active) {
		pthread_mutex_unlock(&ctx->mutex);
		return 0;
	}
	ctx->traversal_active = 1;
	rc = vfsi_for_each_loose_file_locked(ctx, objects_dir, algop,
					    obj_cb, cruft_cb,
					    subdir_cb, data, flags, result);
	ctx->traversal_active = 0;
	/* Reuse row storage within a scan without retaining one peak cohort
	 * for every alternate after Git walks to the next source. */
	vfsi_clear_objects(ctx);
	FREE_AND_NULL(ctx->objects);
	ctx->objects_cap = 0;
	if (vfsi_loose_source(source) != vfsi_loose_source(source->odb->source))
		vfsi_close_connection(ctx);
	pthread_mutex_unlock(&ctx->mutex);
	return rc;
}
