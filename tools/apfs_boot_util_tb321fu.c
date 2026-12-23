// SPDX-License-Identifier: MIT
// TB321FU owner replacement of apfs.fs/Contents/Resources/apfs_boot_util (apfs-boot-shim=1).
//
// In addition to succeeding on read-only root containers (where VM/Preboot/Update/xART role
// volumes are absent because XNU already mounts /System/Volumes/Data and the OS cryptex),
// phase 1 performs a one-time idempotent template backfill + ownership/mode sync + dslocal
// admin account merge from the authentic read-only `/` `/System/Library/Templates/Data` tree
// onto `/System/Volumes/Data` whenever `/System/Volumes/Data/.unixnu_owners_ready` is absent.

#include <CoreFoundation/CoreFoundation.h>
#include <errno.h>
#include <fcntl.h>
#include <fts.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define DATA_ROOT     "/System/Volumes/Data"
#define TEMPLATE_ROOT "/System/Library/Templates/Data"
#define READY_MARKER  "/System/Volumes/Data/.unixnu_owners_ready"
#define STAGE_DSLOCAL "/System/Volumes/Data/private/var/db/.unixnu_seed_dslocal"
#define DSLOCAL_ROOT  "/System/Volumes/Data/private/var/db/dslocal/nodes/Default"

static const char *const kKeepPrefixes[] = {
	"/private/",
	"/Users/",
	"/Library/Preferences/",
	"/Library/Keychains/",
	"/Library/Apple/System/Library/Extensions/",
	"/Library/Apple/System/Library/LaunchAgents/",
	"/Library/Apple/System/Library/LaunchDaemons/",
	"/Library/Apple/System/Library/Receipts/",
	"/Library/Apple/System/Library/InstallerSandboxes/",
};

static const char *const kReadonlyDirs[] = {
	"/Library/Apple/Library",
	"/Library/Apple/usr",
	"/Library/Apple/System/Library/CoreServices",
	"/Library/Apple/System/Library/PrivateFrameworks",
	"/Library/Application Support/Apple",
	"/Library/Documentation",
	"/Library/WebServer",
};

static int
is_readonly_dir(const char *rel)
{
	for (size_t i = 0; i < sizeof(kReadonlyDirs) / sizeof(kReadonlyDirs[0]); i++) {
		if (strcmp(rel, kReadonlyDirs[i]) == 0) {
			return 1;
		}
	}
	return 0;
}

static void
remove_tree(const char *root_path)
{
	struct stat st;
	if (lstat(root_path, &st) != 0) {
		return;
	}
	if (!S_ISDIR(st.st_mode)) {
		(void)chflags(root_path, 0);
		(void)unlink(root_path);
		return;
	}
	char *paths[2] = { (char *)root_path, NULL };
	FTS *ftsp = fts_open(paths, FTS_PHYSICAL | FTS_NOCHDIR | FTS_XDEV, NULL);
	if (!ftsp) {
		return;
	}
	FTSENT *ent;
	while ((ent = fts_read(ftsp)) != NULL) {
		switch (ent->fts_info) {
		case FTS_DP:
			(void)chflags(ent->fts_path, 0);
			(void)rmdir(ent->fts_path);
			break;
		case FTS_F:
		case FTS_SL:
		case FTS_SLNONE:
		case FTS_DEFAULT:
			(void)chflags(ent->fts_path, 0);
			(void)unlink(ent->fts_path);
			break;
		default:
			break;
		}
	}
	(void)fts_close(ftsp);
}

static void
ensure_readonly_dir_symlinks(void)
{
	for (size_t i = 0; i < sizeof(kReadonlyDirs) / sizeof(kReadonlyDirs[0]); i++) {
		char src[1024], dst[1024];
		snprintf(src, sizeof(src), "%s%s", TEMPLATE_ROOT, kReadonlyDirs[i]);
		snprintf(dst, sizeof(dst), "%s%s", DATA_ROOT, kReadonlyDirs[i]);
		struct stat sst;
		if (lstat(src, &sst) != 0) {
			continue;
		}
		struct stat dst_st;
		if (lstat(dst, &dst_st) == 0) {
			if (S_ISLNK(dst_st.st_mode)) {
				char cur[1024];
				ssize_t n = readlink(dst, cur, sizeof(cur) - 1);
				if (n > 0) {
					cur[n] = '\0';
					if (strcmp(cur, src) == 0) {
						(void)lchown(dst, 0, 0);
						continue;
					}
				}
			}
			remove_tree(dst);
		}
		if (symlink(src, dst) == 0) {
			(void)lchown(dst, 0, 0);
			fprintf(stderr, "apfs_boot_util (tb321fu): linked readonly dir %s -> %s\n", dst, src);
		}
	}
}

static int
should_keep_real_file(const char *rel)
{
	for (size_t i = 0; i < sizeof(kKeepPrefixes) / sizeof(kKeepPrefixes[0]); i++) {
		if (strncmp(rel, kKeepPrefixes[i], strlen(kKeepPrefixes[i])) == 0) {
			return 1;
		}
	}
	return 0;
}

static int
copy_regular_file(const char *src, const char *dst, uid_t uid, gid_t gid, mode_t mode)
{
	int sfd = open(src, O_RDONLY);
	if (sfd < 0) {
		return -1;
	}
	int dfd = open(dst, O_WRONLY | O_CREAT | O_TRUNC, mode & 07777);
	if (dfd < 0) {
		close(sfd);
		return -1;
	}
	uint8_t buf[65536];
	for (;;) {
		ssize_t r = read(sfd, buf, sizeof(buf));
		if (r <= 0) {
			break;
		}
		ssize_t off = 0;
		while (off < r) {
			ssize_t w = write(dfd, buf + off, (size_t)(r - off));
			if (w <= 0) {
				close(sfd);
				close(dfd);
				return -1;
			}
			off += w;
		}
	}
	(void)fchown(dfd, uid, gid);
	(void)fchmod(dfd, mode & 07777);
	close(dfd);
	close(sfd);
	return 0;
}

static void
chown_recursive(const char *root_path, uid_t uid, gid_t gid)
{
	char *paths[2] = { (char *)root_path, NULL };
	FTS *ftsp = fts_open(paths, FTS_PHYSICAL | FTS_NOCHDIR | FTS_XDEV, NULL);
	if (!ftsp) {
		return;
	}
	FTSENT *ent;
	while ((ent = fts_read(ftsp)) != NULL) {
		switch (ent->fts_info) {
		case FTS_D:
		case FTS_F:
		case FTS_SL:
		case FTS_SLNONE:
		case FTS_DEFAULT:
			(void)lchown(ent->fts_path, uid, gid);
			break;
		default:
			break;
		}
	}
	(void)fts_close(ftsp);
}

static void
fix_explicit_file(const char *path, uid_t uid, gid_t gid, mode_t mode)
{
	struct stat st;
	if (lstat(path, &st) != 0) {
		return;
	}
	(void)lchown(path, uid, gid);
	if (!S_ISLNK(st.st_mode)) {
		(void)chmod(path, mode);
	}
}

static void
cf_array_append_unique_str(CFMutableDictionaryRef dict, CFStringRef key, CFStringRef val)
{
	CFTypeRef cur = CFDictionaryGetValue(dict, key);
	CFMutableArrayRef arr = NULL;
	if (cur && CFGetTypeID(cur) == CFArrayGetTypeID()) {
		arr = CFArrayCreateMutableCopy(kCFAllocatorDefault, 0, (CFArrayRef)cur);
	} else {
		arr = CFArrayCreateMutable(kCFAllocatorDefault, 0, &kCFTypeArrayCallBacks);
	}
	if (!arr) {
		return;
	}
	CFIndex n = CFArrayGetCount(arr);
	int exists = 0;
	for (CFIndex i = 0; i < n; i++) {
		CFTypeRef item = CFArrayGetValueAtIndex(arr, i);
		if (item && CFGetTypeID(item) == CFStringGetTypeID() &&
		    CFStringCompare((CFStringRef)item, val, 0) == kCFCompareEqualTo) {
			exists = 1;
			break;
		}
	}
	if (!exists) {
		CFArrayAppendValue(arr, val);
	}
	CFDictionarySetValue(dict, key, arr);
	CFRelease(arr);
}

static void
merge_group_plist(const char *group_plist_path, const char *username, const char *guid)
{
	struct stat st;
	if (stat(group_plist_path, &st) != 0 || st.st_size <= 0 || st.st_size > (1 << 20)) {
		return;
	}
	int fd = open(group_plist_path, O_RDONLY);
	if (fd < 0) {
		return;
	}
	uint8_t *buf = (uint8_t *)malloc((size_t)st.st_size);
	if (!buf) {
		close(fd);
		return;
	}
	ssize_t got = read(fd, buf, (size_t)st.st_size);
	close(fd);
	if (got != st.st_size) {
		free(buf);
		return;
	}
	CFDataRef data = CFDataCreate(kCFAllocatorDefault, buf, (CFIndex)got);
	free(buf);
	if (!data) {
		return;
	}
	CFPropertyListRef plist = CFPropertyListCreateWithData(
	    kCFAllocatorDefault, data, kCFPropertyListMutableContainersAndLeaves, NULL, NULL);
	CFRelease(data);
	if (!plist || CFGetTypeID(plist) != CFDictionaryGetTypeID()) {
		if (plist) {
			CFRelease(plist);
		}
		return;
	}
	CFMutableDictionaryRef dict = (CFMutableDictionaryRef)plist;
	CFStringRef cfUser = CFStringCreateWithCString(kCFAllocatorDefault, username, kCFStringEncodingUTF8);
	CFStringRef cfGuid = CFStringCreateWithCString(kCFAllocatorDefault, guid, kCFStringEncodingUTF8);
	if (cfUser && cfGuid) {
		cf_array_append_unique_str(dict, CFSTR("users"), cfUser);
		cf_array_append_unique_str(dict, CFSTR("groupmembers"), cfGuid);
		CFDataRef outData = CFPropertyListCreateData(
		    kCFAllocatorDefault, dict, kCFPropertyListBinaryFormat_v1_0, 0, NULL);
		if (outData) {
			int ofd = open(group_plist_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
			if (ofd >= 0) {
				(void)write(ofd, CFDataGetBytePtr(outData), (size_t)CFDataGetLength(outData));
				(void)fchown(ofd, 0, 0);
				(void)fchmod(ofd, 0600);
				close(ofd);
			}
			CFRelease(outData);
		}
	}
	if (cfUser) {
		CFRelease(cfUser);
	}
	if (cfGuid) {
		CFRelease(cfGuid);
	}
	CFRelease(plist);
}

static void
install_staged_dslocal_account(void)
{
	char acctBuf[256] = {0};
	int fd = open(STAGE_DSLOCAL "/account.txt", O_RDONLY);
	if (fd < 0) {
		return;
	}
	ssize_t n = read(fd, acctBuf, sizeof(acctBuf) - 1);
	close(fd);
	if (n <= 0) {
		return;
	}
	char *nl1 = strchr(acctBuf, '\n');
	if (!nl1) {
		return;
	}
	*nl1 = '\0';
	char *guid = nl1 + 1;
	char *nl2 = strchr(guid, '\n');
	if (nl2) {
		*nl2 = '\0';
	}
	const char *user = acctBuf;
	if (*user == '\0' || *guid == '\0') {
		return;
	}
	char srcUserPlist[512], dstUserPlist[512];
	snprintf(srcUserPlist, sizeof(srcUserPlist), "%s/%s.plist", STAGE_DSLOCAL, user);
	(void)mkdir(DATA_ROOT "/private/var/db/dslocal", 0755);
	(void)chown(DATA_ROOT "/private/var/db/dslocal", 0, 0);
	(void)mkdir(DATA_ROOT "/private/var/db/dslocal/nodes", 0755);
	(void)chown(DATA_ROOT "/private/var/db/dslocal/nodes", 0, 0);
	(void)mkdir(DSLOCAL_ROOT, 0700);
	(void)chown(DSLOCAL_ROOT, 0, 0);
	(void)mkdir(DSLOCAL_ROOT "/users", 0700);
	(void)chown(DSLOCAL_ROOT "/users", 0, 0);
	(void)mkdir(DSLOCAL_ROOT "/groups", 0700);
	(void)chown(DSLOCAL_ROOT "/groups", 0, 0);
	snprintf(dstUserPlist, sizeof(dstUserPlist), "%s/users/%s.plist", DSLOCAL_ROOT, user);
	if (copy_regular_file(srcUserPlist, dstUserPlist, 0, 0, 0600) == 0) {
		merge_group_plist(DSLOCAL_ROOT "/groups/admin.plist", user, guid);
		merge_group_plist(DSLOCAL_ROOT "/groups/staff.plist", user, guid);
		fprintf(stderr, "apfs_boot_util (tb321fu): installed dslocal admin user %s (%s)\n", user, guid);
	} else {
		fprintf(stderr, "apfs_boot_util (tb321fu): FAILED installing dslocal user %s -> %s (errno=%d)\n",
		    srcUserPlist, dstUserPlist, errno);
	}
}

static void
sync_data_owners_once(void)
{
	struct stat st;
	ensure_readonly_dir_symlinks();
	if (lstat(READY_MARKER, &st) == 0 &&
	    lstat(DSLOCAL_ROOT "/users/root.plist", &st) == 0 &&
	    lstat(DSLOCAL_ROOT "/users/unixnu.plist", &st) == 0 &&
	    lstat(DSLOCAL_ROOT "/groups/admin.plist", &st) == 0) {
		return;
	}
	if (lstat(DATA_ROOT, &st) != 0 || lstat(TEMPLATE_ROOT, &st) != 0) {
		return;
	}

	fprintf(stderr, "apfs_boot_util (tb321fu): syncing Data template & owners from %s -> %s\n",
	    TEMPLATE_ROOT, DATA_ROOT);

	(void)chown(DATA_ROOT, 0, 0);
	(void)chmod(DATA_ROOT, 0755);

	char *paths[2] = { (char *)TEMPLATE_ROOT, NULL };
	FTS *ftsp = fts_open(paths, FTS_PHYSICAL | FTS_NOCHDIR, NULL);
	size_t synced = 0, backfilled = 0;
	if (ftsp) {
		const size_t prefix_len = strlen(TEMPLATE_ROOT);
		FTSENT *ent;
		while ((ent = fts_read(ftsp)) != NULL) {
			if (ent->fts_info != FTS_D && ent->fts_info != FTS_F &&
			    ent->fts_info != FTS_SL && ent->fts_info != FTS_SLNONE &&
			    ent->fts_info != FTS_DEFAULT) {
				continue;
			}
			const char *rel = ent->fts_path + prefix_len;
			if (*rel == '\0') {
				continue;
			}
			if (strncmp(rel, "/Library/GPUBundles", 19) == 0 || is_readonly_dir(rel)) {
				if (ent->fts_info == FTS_D) {
					(void)fts_set(ftsp, ent, FTS_SKIP);
				}
				continue;
			}
			char dst[1024];
			int n = snprintf(dst, sizeof(dst), "%s%s", DATA_ROOT, rel);
			if (n <= 0 || (size_t)n >= sizeof(dst) || !ent->fts_statp) {
				continue;
			}
			uid_t uid = ent->fts_statp->st_uid;
			gid_t gid = ent->fts_statp->st_gid;
			mode_t mode = ent->fts_statp->st_mode & 07777;

			struct stat dst_st;
			if (lstat(dst, &dst_st) != 0) {
				if (errno != ENOENT) {
					continue;
				}
				/* Backfill entries that were 0700 root-only on host (e.g. dslocal/nodes/Default) */
				if (ent->fts_info == FTS_D) {
					if (mkdir(dst, mode) == 0) {
						(void)lchown(dst, uid, gid);
						(void)chmod(dst, mode);
						backfilled++;
					}
				} else if (ent->fts_info == FTS_SL || ent->fts_info == FTS_SLNONE) {
					char target[1024];
					ssize_t tl = readlink(ent->fts_path, target, sizeof(target) - 1);
					if (tl > 0) {
						target[tl] = '\0';
						if (symlink(target, dst) == 0) {
							(void)lchown(dst, uid, gid);
							backfilled++;
						}
					}
				} else if (ent->fts_info == FTS_F) {
					if (should_keep_real_file(rel)) {
						if (copy_regular_file(ent->fts_path, dst, uid, gid, mode) == 0) {
							backfilled++;
						}
					} else {
						if (symlink(ent->fts_path, dst) == 0) {
							(void)lchown(dst, uid, gid);
							backfilled++;
						}
					}
				}
				continue;
			}

			(void)lchown(dst, uid, gid);
			if (!S_ISLNK(dst_st.st_mode) && !S_ISLNK(ent->fts_statp->st_mode)) {
				(void)chmod(dst, mode);
			}
			synced++;
			if (ent->fts_info == FTS_D && S_ISLNK(dst_st.st_mode)) {
				(void)fts_set(ftsp, ent, FTS_SKIP);
			}
		}
		(void)fts_close(ftsp);
	}

	install_staged_dslocal_account();

	fix_explicit_file(DATA_ROOT "/private/tmp", 0, 0, 01777);
	fix_explicit_file(DATA_ROOT "/private/var/tmp", 0, 0, 01777);
	fix_explicit_file(DATA_ROOT "/private/var/db/.AppleSetupDone", 0, 0, 0644);
	fix_explicit_file(DATA_ROOT "/private/etc/kcpassword", 0, 0, 0600);
	fix_explicit_file(DATA_ROOT "/Library/Managed Preferences", 0, 0, 0755);
	fix_explicit_file(DATA_ROOT "/Library/Managed Preferences/com.apple.SetupAssistant.managed.plist", 0, 0, 0644);
	fix_explicit_file(DATA_ROOT "/Library/Preferences/com.apple.loginwindow.plist", 0, 0, 0644);
	fix_explicit_file(DATA_ROOT "/Library/Preferences/com.apple.keyboardtype.plist", 0, 0, 0644);
	fix_explicit_file(DATA_ROOT "/Library/Preferences/.GlobalPreferences.plist", 0, 0, 0644);
	fix_explicit_file(DATA_ROOT "/Library/LaunchDaemons", 0, 0, 0755);
	fix_explicit_file(DATA_ROOT "/Library/LaunchDaemons/com.tb321fu.diagd.plist", 0, 0, 0644);
	fix_explicit_file(DATA_ROOT "/Library/LaunchDaemons/org.unixnu.wifi.supplicant.plist", 0, 0, 0644);
	chown_recursive(DATA_ROOT "/private/var/root", 0, 0);
	chown_recursive(DATA_ROOT "/Users/unixnu", 501, 20);
	fix_explicit_file(DATA_ROOT "/Users/Shared", 0, 0, 01777);
	fix_explicit_file(DATA_ROOT "/Users/Shared/tb321fu-diag", 0, 0, 0777);

	struct stat st_root = {0}, st_user = {0}, st_admin = {0};
	int ok_root = (lstat(DSLOCAL_ROOT "/users/root.plist", &st_root) == 0);
	int ok_user = (lstat(DSLOCAL_ROOT "/users/unixnu.plist", &st_user) == 0);
	int ok_admin = (lstat(DSLOCAL_ROOT "/groups/admin.plist", &st_admin) == 0);
	fprintf(stderr, "apfs_boot_util (tb321fu): dslocal check root=%d(%lld) unixnu=%d(%lld) admin=%d(%lld)\n",
	    ok_root, (long long)st_root.st_size, ok_user, (long long)st_user.st_size, ok_admin, (long long)st_admin.st_size);

	int fd = open(READY_MARKER, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd >= 0) {
		char msg[160];
		int len = snprintf(msg, sizeof(msg), "synced=%zu backfilled=%zu\n", synced, backfilled);
		if (len > 0) {
			(void)write(fd, msg, (size_t)len);
		}
		(void)fsync(fd);
		(void)close(fd);
	}
	sync();
	fprintf(stderr, "apfs_boot_util (tb321fu): synced=%zu backfilled=%zu -> %s\n",
	    synced, backfilled, READY_MARKER);
}

int
main(int argc, char **argv)
{
	const char *phase = argc > 1 ? argv[1] : "?";
	if (argc > 1 && strcmp(argv[1], "1") == 0) {
		sync_data_owners_once();
	}
	fprintf(stderr, "apfs_boot_util (tb321fu): phase %s: Data is mounted by the kernel; read-only root container OK\n",
	    phase);
	return 0;
}
