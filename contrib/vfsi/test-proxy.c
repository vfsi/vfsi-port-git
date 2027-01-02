#include <vfsi.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

static void *library(void) {
    static void *handle;
    if (!handle) { handle = dlopen(getenv("VFSI_TEST_REAL_LIBRARY"), RTLD_NOW | RTLD_LOCAL); if (!handle) abort(); }
    return handle;
}
#define RESOLVE(name) __typeof__(&name) fn; do { void *sym = dlsym(library(), #name); if (!sym) abort(); memcpy(&fn, &sym, sizeof(fn)); } while (0)
uint32_t vfsi_abi_version(void) { return getenv("VFSI_TEST_BAD_ABI") ? 999 : VFSI_ABI_VERSION; }
static void session_event(const char *event, vfsi_fs *fs) {
    const char *trace = getenv("VFSI_TEST_SESSION_LOG");
    if (trace) {
	FILE *file = fopen(trace, "a");
	if (!file) abort();
	fprintf(file, "%s %p\n", event, (void *)fs);
	fclose(file);
    }
}
void vfsi_free(vfsi_fs *fs) { RESOLVE(vfsi_free); session_event("free", fs); fn(fs); }
int vfsi_local_open_mount(const char *a, const char *b, vfsi_fs **out) {
    if (getenv("VFSI_TEST_OPEN_FAIL")) { *out = NULL; return EIO; }
    RESOLVE(vfsi_local_open_mount);
    int rc = fn(a,b,out);
    if (!rc) session_event("open", *out);
    return rc;
}
int vfsi_nfs_open_mount_export(const char *a,const char *b,const char *c,vfsi_fs **out) {
    if (getenv("VFSI_TEST_OPEN_FAIL")) { *out = NULL; return EIO; }
    RESOLVE(vfsi_nfs_open_mount_export); return fn(a,b,c,out);
}
#ifndef VFSI_TEST_NO_PREFETCH
int vfsi_vprefetch_entries(vfsi_fs *fs, vfsi_prefetch_op *ops, size_t count,
			   size_t *remaining, size_t limit) {
    RESOLVE(vfsi_vprefetch_entries);
    int rc = fn(fs, ops, count, remaining, limit);
    const char *trace = getenv("VFSI_TEST_CALL_LOG");
    if (getenv("VFSI_TEST_SHORT_PREFETCH")) {
	for (size_t i = 0; i < count; i++) {
	    if (ops[i].data && ops[i].len > 1) {
		/* Keep a nonempty payload, shorter than the listed object. */
		ops[i].len = 1;
		fprintf(stderr, "vfsi-test: shortened prefetch\n");
	    }
	}
    }
    if (trace) {
	FILE *file = fopen(trace, "a");
	if (!file) abort();
	for (size_t i = 0; i < count; i++)
	    if (ops[i].data) fprintf(file, "read-bytes %zu\n", ops[i].len);
	fclose(file);
    }
    return rc;
}
#endif
#ifndef VFSI_TEST_NO_CURSOR_FREE
void vfsi_dir_cursor_free(vfsi_dir_cursor *cursor) {
    RESOLVE(vfsi_dir_cursor_free); fn(cursor);
}
#endif
struct cursor_forwarding { vfsi_vvisit_cb cb; void *data; int fanout; unsigned seen; };
static bool forward_cursor(size_t index, const char *dir, const char *name,
			   const vfsi_attrs *attrs, const vfsi_object_id *id,
			   vfsi_dir_cursor *child, void *opaque) {
    struct cursor_forwarding *state = opaque;
    vfsi_attrs altered = *attrs;
    vfsi_object_id identity = { 0 };
    if (id) identity = *id;
    if (!state->fanout && getenv("VFSI_TEST_ROOT_MODE")) altered.returned &= ~VFSI_ATTR_MODE;
    if (state->fanout) {
	if (getenv("VFSI_TEST_NO_MODE")) altered.returned &= ~VFSI_ATTR_MODE;
	if (getenv("VFSI_TEST_NO_FILEID")) altered.returned &= ~VFSI_ATTR_FILEID;
	if (getenv("VFSI_TEST_MISSING")) {
	    altered.returned = VFSI_ATTR_MODE | VFSI_ATTR_FILEID;
	    altered.size = 4194304;
	    altered.blocks = 8192;
	}
	if (getenv("VFSI_TEST_BAD_TIME")) altered.mtime_nsec = 1000000000;
	if (getenv("VFSI_TEST_BAD_ID")) identity.version = 999;
	if (getenv("VFSI_TEST_BAD_INDEX")) index = SIZE_MAX;
    } else if (getenv("VFSI_TEST_BAD_ROOT") && strlen(name)==2 && ++state->seen==2)
	return state->cb(index,dir,name,NULL,id,child,state->data);
    return state->cb(index,dir,name,&altered,id ? &identity : NULL,child,state->data);
}
int vfsi_vvisit(vfsi_fs *fs,const char *const *paths,
	vfsi_dir_cursor **cursors,size_t count,const vfsi_listing_options *options, uint32_t flags,
	vfsi_vvisit_cb cb,void *data,vfsi_listing_result *results) {
    RESOLVE(vfsi_vvisit);
    static unsigned group;
    const char *name = strrchr(paths[0],'/');
    int fanout = name && strlen(name+1)==2;
    const char *trace = getenv("VFSI_TEST_CALL_LOG");
    /* Only callbacks that use stat or payloads need object sizes. */
    if (!options || (!fanout && (flags != VFSI_LIST_CHILDREN || options->attributes != VFSI_ATTR_MODE)))
	abort();
    if (fanout && !flags) {
	if (options->attributes != VFSI_ATTR_MODE || options->optional_attributes) abort();
    } else if (fanout && (getenv("VFSI_TEST_NAMES_ONLY") || flags != VFSI_LIST_IDENTITIES ||
			 !(options->attributes & VFSI_ATTR_FILEID))) {
	abort();
    }
    if (fanout) {
	const char *failure = getenv("VFSI_TEST_GROUP_FAIL");
	const char *timeout = getenv("VFSI_TEST_GROUP_TIMEOUT");
	const char *io_error = getenv("VFSI_TEST_GROUP_IO");
	const char *incomplete = getenv("VFSI_TEST_GROUP_INCOMPLETE");
	group++;
	if (trace) { FILE *file=fopen(trace,"a"); if(!file) abort();
	    fprintf(file,"group %u %zu\n",group,count); fclose(file); }
	/* Fail preflight without consuming cursors: caller must release them. */
	if (failure && group==(unsigned)atoi(failure)) return EFBIG;
	if (timeout && group>=(unsigned)atoi(timeout)) return ETIMEDOUT;
	if (io_error && group>=(unsigned)atoi(io_error)) return EIO;
	if (incomplete && group==(unsigned)atoi(incomplete)) return 0;
    }
    struct cursor_forwarding state={cb,data,fanout,0};
    int rc = fn(fs,paths,cursors,count,options,flags,forward_cursor,&state,results);
    if (fanout) {
	const char *freshen = getenv("VFSI_TEST_FRESHEN");
	if (!rc && freshen && utimensat(AT_FDCWD, freshen, NULL, 0)) abort();
	if (!rc && getenv("VFSI_TEST_BAD_COUNT")) results[0].delivered++;
	if (getenv("VFSI_TEST_PARTIAL")) return EFBIG;
    }
    if (!rc && !fanout && getenv("VFSI_TEST_BAD_ROOT_COUNT"))
	results[0].delivered++;
    return rc;
}
