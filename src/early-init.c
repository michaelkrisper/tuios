/*
 * early-init: runs before systemd (init= on the kernel command line). Mounts what
 * systemd would wait for or lose time with, then loads the graphics driver and
 * reads the files needed on the way to the first prompt, while systemd starts as
 * usual. Should anything here fail, systemd does it itself, only later.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <glob.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>

#define SYSTEMD "/usr/lib/systemd/systemd"
#define LIST "/usr/local/lib/mbp11/readahead"
#define SMALL_READERS 4
#define CHUNK (1024 * 1024)

static void mounts(void)
{
	const unsigned long safe = MS_NOSUID | MS_NODEV | MS_NOEXEC;

	mount("proc", "/proc", "proc", safe, NULL);
	mount("sysfs", "/sys", "sysfs", safe, NULL);
	/*
	 * An empty cover: mounting the real thing reads all variables, 0.4 s, and
	 * the kernel does it again on every resume. For efibootmgr:
	 * mount -t efivarfs efivarfs /sys/firmware/efi/efivars
	 */
	mount("none", "/sys/firmware/efi/efivars", "tmpfs", safe | MS_RDONLY, "size=4k");
	/*
	 * As in fstab and tmp.mount, but without waiting for udev and the swap file.
	 * systemd adopts both and cannot add usrquota (its limit per user) later.
	 */
	mount("/dev/sda3", "/home", "btrfs", MS_NOATIME, "subvol=/arch-home");
	mount("tmpfs", "/tmp", "tmpfs", MS_NOSUID | MS_NODEV | MS_STRICTATIME,
	      "mode=1777,size=50%,nr_inodes=1m,usrquota");
}

/*
 * The pacman hooks keep a copy of the modules during a kernel update. If it still has
 * its name, the power failed in the middle and the originals are damaged or gone.
 */
static void restore_modules(void)
{
	char saved[128], live[128];
	struct utsname u;

	uname(&u);
	snprintf(saved, sizeof(saved), "/usr/lib/modules/backup/%s", u.release);
	snprintf(live, sizeof(live), "/usr/lib/modules/%s", u.release);
	if (!renameat2(AT_FDCWD, saved, AT_FDCWD, live, RENAME_EXCHANGE))
		rename(saved, "/usr/lib/modules/backup/new");
	else
		rename(saved, live);
}

/*
 * One request at a time: a full queue would make everybody else wait up to 0.1 s
 * for each small read.
 */
static void read_file(const char *path)
{
	int fd = open(path, O_RDONLY | O_NONBLOCK);
	struct stat st;
	char last;

	if (fd < 0)
		return;
	if (!fstat(fd, &st) && S_ISREG(st.st_mode)) {
		for (off_t pos = 0; pos < st.st_size; pos += CHUNK) {
			off_t end = pos + CHUNK < st.st_size ? pos + CHUNK : st.st_size;

			readahead(fd, pos, CHUNK);
			if (pread(fd, &last, 1, end - 1) != 1)
				break;
		}
	}
	close(fd);
}

/* The files before the blank line in the list (large = 0) or after it. */
static void read_list(int large, int reader, int readers)
{
	FILE *list = fopen(LIST, "r");
	int block = 0, count = 0;
	char line[256];
	glob_t g;

	while (list && fgets(line, sizeof(line), list)) {
		line[strcspn(line, "\n")] = 0;
		if (!*line)
			block++;
		if (block != large || *line != '/' || glob(line, 0, NULL, &g))
			continue;
		for (size_t i = 0; i < g.gl_pathc; i++)
			if (count++ % readers == reader)
				read_file(g.gl_pathv[i]);
		globfree(&g);
	}
}

static void read_ahead(void)
{
	for (int i = 0; i < SMALL_READERS; i++) {
		if (!fork()) {
			read_list(0, i, SMALL_READERS);
			_exit(0);
		}
	}
	if (!fork()) {
		read_list(1, 0, 1);
		_exit(0);
	}
}

int main(int argc, char **argv)
{
	/* For measuring, after dropping the page cache. */
	if (argc > 1 && !strcmp(argv[1], "--read")) {
		read_ahead();
		return 0;
	}
	if (getpid() == 1) {
		mounts();
		restore_modules();
		/* mbp11 needs i915. systemd tries vsock, which alone takes 50 ms. */
		if (!fork()) {
			execl("/usr/bin/modprobe", "modprobe", "-qa", "i915", "mbp11", "vsock", NULL);
			_exit(1);
		}
		read_ahead();
	}
	argv[0] = SYSTEMD;
	execv(SYSTEMD, argv);
	return 1;
}
