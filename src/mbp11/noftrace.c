// SPDX-License-Identifier: GPL-2.0
/*
 * Takes a kernel module out of ftrace, in place. Loading i915 spends 0.6 s
 * looking up the name of each of its 6000 traceable functions, and systemd
 * waits on the same lock. Without the list (__mcount_loc) there is nothing to
 * look up; the calls to __fentry__ become the NOPs that ftrace would write.
 * The old signature goes as well: a wrong one is fatal, a missing one is not.
 */
#include <elf.h>
#include <endian.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAGIC "~Module signature appended~\n"

int main(int argc, char **argv)
{
	static const unsigned char nop[5] = { 0x0f, 0x1f, 0x44, 0x00, 0x00 };
	const size_t magic = sizeof(MAGIC) - 1;
	unsigned long calls = 0, lists = 0;
	struct stat st;
	size_t size;
	int fd;

	if (argc != 2 || (fd = open(argv[1], O_RDWR)) < 0 || fstat(fd, &st)) {
		perror(argc == 2 ? argv[1] : "usage: noftrace MODULE.ko");
		return 1;
	}
	size = st.st_size;
	unsigned char *f = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (f == MAP_FAILED || size < sizeof(Elf64_Ehdr) || memcmp(f, ELFMAG, SELFMAG))
		return 1;

	Elf64_Ehdr *eh = (Elf64_Ehdr *)f;
	Elf64_Shdr *sh = (Elf64_Shdr *)(f + eh->e_shoff);
	const char *names = (char *)f + sh[eh->e_shstrndx].sh_offset;

	for (int i = 1; i < eh->e_shnum; i++) {
		if (!strcmp(names + sh[i].sh_name, "__mcount_loc")) {
			sh[i].sh_flags &= ~SHF_ALLOC;	/* the loader skips it */
			lists++;
		}
		if (sh[i].sh_type != SHT_RELA || !(sh[sh[i].sh_info].sh_flags & SHF_EXECINSTR))
			continue;

		const Elf64_Shdr *symtab = &sh[sh[i].sh_link];
		const Elf64_Sym *sym = (Elf64_Sym *)(f + symtab->sh_offset);
		const char *str = (char *)f + sh[symtab->sh_link].sh_offset;
		unsigned char *text = f + sh[sh[i].sh_info].sh_offset;
		Elf64_Rela *r = (Elf64_Rela *)(f + sh[i].sh_offset);

		for (Elf64_Rela *end = r + sh[i].sh_size / sizeof(*r); r < end; r++) {
			if (strcmp(str + sym[ELF64_R_SYM(r->r_info)].st_name, "__fentry__"))
				continue;
			if (text[r->r_offset - 1] != 0xe8) {
				fprintf(stderr, "%s: no call at %#lx\n", argv[1], (long)r->r_offset);
				return 1;
			}
			memcpy(text + r->r_offset - 1, nop, sizeof(nop));
			memset(r, 0, sizeof(*r));	/* R_X86_64_NONE */
			calls++;
		}
	}
	if (size > magic + 12 && !memcmp(f + size - magic, MAGIC, magic)) {
		unsigned int len;

		memcpy(&len, f + size - magic - 4, 4);
		if (ftruncate(fd, size - magic - 12 - be32toh(len)))
			return 1;
	}
	printf("%s: %lu calls\n", argv[1], calls);
	return !(calls && lists);
}
