/*
 * NX2: an extension's .crx put on the card, unpacked next to it, for
 * --load-extension (host_nx.c): sdmc:/switch/ounceweb/extensions/
 * <name>.crx becomes extensions/<name>/. A .zip is taken the same way.
 *
 * A CRX is "Cr24", its version, the length of its signature header, the
 * header, then a ZIP. The ZIP is read by its central directory (sizes are
 * there even when the entries have data descriptors); entries are stored or
 * deflated (zlib).
 */
#include "nx2_crx.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <zlib.h>

static uint32_t le16(const uint8_t *p)
{
	return p[0] | p[1] << 8;
}

static uint32_t le32(const uint8_t *p)
{
	return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

/* Makes the folders of path, up to its last '/'. */
static void make_dirs(char *path)
{
	for (char *p = strchr(path + 6, '/'); p; p = strchr(p + 1, '/')) {
		*p = 0;
		mkdir(path, 0777);
		*p = '/';
	}
}

static int write_file(const char *path, const uint8_t *data, size_t len)
{
	FILE *f = fopen(path, "wb");
	int ok = f && fwrite(data, 1, len, f) == len;

	if (f)
		fclose(f);
	return ok;
}

int nx2_crx_unpack(const char *crx_path, const char *out_dir)
{
	FILE *f = fopen(crx_path, "rb");
	uint8_t *buf = NULL, *zip, *end_rec = NULL;
	long size;
	size_t zip_len, cd, entries;
	int files = 0;

	if (!f)
		return -1;
	fseek(f, 0, SEEK_END);
	size = ftell(f);
	rewind(f);
	if (size < 22 || size > (64L << 20) || !(buf = malloc(size)) || fread(buf, 1, size, f) != (size_t)size) {
		fclose(f);
		free(buf);
		return -1;
	}
	fclose(f);
	zip = buf;
	zip_len = size;
	if (!memcmp(buf, "Cr24", 4)) {
		uint32_t version = le32(buf + 4), skip;

		if (version == 3)
			skip = 12 + le32(buf + 8);
		else   /* CRX2: key and signature lengths */
			skip = 16 + le32(buf + 8) + le32(buf + 12);
		if (skip >= (size_t)size)
			goto bad;
		zip = buf + skip;
		zip_len = size - skip;
	}
	/* The end of central directory record, searched for from the end. */
	for (long i = (long)zip_len - 22; i >= 0 && i >= (long)zip_len - 22 - 65535; i--)
		if (le32(zip + i) == 0x06054b50) {
			end_rec = zip + i;
			break;
		}
	if (!end_rec)
		goto bad;
	entries = le16(end_rec + 10);
	cd = le32(end_rec + 16);
	mkdir(out_dir, 0777);
	for (size_t e = 0; e < entries; e++) {
		uint32_t method, csize, usize, nlen, xlen, clen, local;
		const uint8_t *h = zip + cd, *data;
		char path[1024];
		uint8_t *out;

		if (cd + 46 > zip_len || le32(h) != 0x02014b50)
			goto bad;
		method = le16(h + 10);
		csize = le32(h + 20);
		usize = le32(h + 24);
		nlen = le16(h + 28);
		xlen = le16(h + 30);
		clen = le16(h + 32);
		local = le32(h + 42);
		cd += 46 + nlen + xlen + clen;
		if (cd > zip_len || local + 30 > zip_len || le32(zip + local) != 0x04034b50)
			goto bad;
		data = zip + local + 30 + le16(zip + local + 26) + le16(zip + local + 28);
		if (data + csize > zip + zip_len)
			goto bad;
		/* Its name, which must stay inside out_dir. */
		if (snprintf(path, sizeof(path), "%s/%.*s", out_dir, (int)nlen, (const char *)h + 46) >= (int)sizeof(path) ||
		    strstr(path, "..") || h[46] == '/')
			continue;
		make_dirs(path);
		if (path[strlen(path) - 1] == '/')
			continue;   /* a folder */
		if (method == 0) {
			if (!write_file(path, data, csize))
				goto bad;
		} else if (method == 8) {
			z_stream z = { 0 };

			out = malloc(usize ? usize : 1);
			if (!out || inflateInit2(&z, -MAX_WBITS) != Z_OK) {
				free(out);
				goto bad;
			}
			z.next_in = (Bytef *)data;
			z.avail_in = csize;
			z.next_out = out;
			z.avail_out = usize;
			int rc = inflate(&z, Z_FINISH);

			inflateEnd(&z);
			if (rc != Z_STREAM_END || z.total_out != usize || !write_file(path, out, usize)) {
				free(out);
				goto bad;
			}
			free(out);
		} else {
			continue;
		}
		files++;
	}
	free(buf);
	return files;
bad:
	free(buf);
	return -1;
}
