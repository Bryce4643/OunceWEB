/*
 * NX2: writes a website's tile for hbmenu: a copy of forwarder.nro (made by
 * build-nx.sh from gx/forwarder/) with the site in it, and the site's name
 * and icon in place of the template's.
 *
 * An NRO is its program (the header at 0x10 says how long: its size at
 * 0x18), then its assets: "ASET", a version, and where the icon, the NACP
 * and the RomFS are, from the start of the assets. The program part is kept
 * but for the site, written after its marker (gx/forwarder/main.c); the
 * assets are made anew: the page's JPEG, and the template's NACP with the
 * site's name.
 */
#include "nx2_forwarder.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Not .nro, so that hbmenu sees one program in the folder (build-nx.sh). */
#define TEMPLATE "sdmc:/switch/ounceweb/site-tile.bin"
#define MARKER "NX2SITE1"
#define SITE_ROOM 2048
#define NACP_SIZE 0x4000

static uint32_t le32(const uint8_t *p)
{
	return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t le64(const uint8_t *p)
{
	return le32(p) | (uint64_t)le32(p + 4) << 32;
}

static void put64(uint8_t *p, uint64_t v)
{
	for (int i = 0; i < 8; i++)
		p[i] = v >> (8 * i);
}

size_t nx2_base64_decode(const char *in, uint8_t *out, size_t room)
{
	uint32_t bits = 0;
	int count = 0;
	size_t n = 0;

	for (; *in && *in != '='; in++) {
		int v;
		char c = *in;

		if (c >= 'A' && c <= 'Z') v = c - 'A';
		else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
		else if (c >= '0' && c <= '9') v = c - '0' + 52;
		else if (c == '+' || c == '-') v = 62;
		else if (c == '/' || c == '_') v = 63;
		else continue;
		bits = bits << 6 | v;
		if (++count == 4) {
			if (n + 3 > room)
				return 0;
			out[n++] = bits >> 16;
			out[n++] = bits >> 8;
			out[n++] = bits;
			bits = 0;
			count = 0;
		}
	}
	if (count == 3 && n + 2 <= room) {
		out[n++] = bits >> 10;
		out[n++] = bits >> 2;
	} else if (count == 2 && n + 1 <= room) {
		out[n++] = bits >> 4;
	}
	return n;
}

/* A file name for hbmenu's folder out of the site's name: letters, digits
 * and a few marks; the rest dropped. */
static void file_name(const char *name, char *out, size_t room)
{
	size_t n = 0;

	for (; *name && n + 1 < room && n < 40; name++) {
		unsigned char c = *name;

		if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '(' || c == ')' || c == '\'' || c == '!' ||
		    (c == ' ' && n && out[n - 1] != ' '))
			out[n++] = c;
	}
	while (n && (out[n - 1] == ' ' || out[n - 1] == '.'))
		n--;
	out[n] = 0;
	if (!n)
		snprintf(out, room, "Website");
}

static void host_of(const char *url, char *out, size_t room)
{
	const char *p = strstr(url, "://");
	size_t n;

	p = p ? p + 3 : url;
	if (!strncmp(p, "www.", 4))
		p += 4;
	n = strcspn(p, "/?#:");
	if (n >= room)
		n = room - 1;
	memcpy(out, p, n);
	out[n] = 0;
}

int nx2_forwarder_write(const char *url, const char *name, const uint8_t *jpeg, size_t jpeg_len, const char *flags,
			char *message, size_t room)
{
	FILE *f = fopen(TEMPLATE, "rb");
	uint8_t *nro = NULL, *out = NULL, *mark = NULL, *assets, *nacp;
	long size;
	size_t nro_size, total;
	char base[48], path[128], host[128];
	int ok = 0;

	if (!f) {
		snprintf(message, room, "site-tile.bin is missing from\nsdmc:/switch/ounceweb. Copy the whole\nOunceWEB folder to the SD card again.");
		return 0;
	}
	if (strlen(url) > SITE_ROOM - 32) {
		fclose(f);
		snprintf(message, room, "This page's address is too long for a tile.");
		return 0;
	}
	fseek(f, 0, SEEK_END);
	size = ftell(f);
	rewind(f);
	if (size > 0x80 && size < (16L << 20) && (nro = malloc(size)) && fread(nro, 1, size, f) != (size_t)size) {
		free(nro);
		nro = NULL;
	}
	fclose(f);
	if (!nro || memcmp(nro + 0x10, "NRO0", 4)) {
		snprintf(message, room, "site-tile.bin is damaged.");
		goto out;
	}
	nro_size = le32(nro + 0x18);
	assets = nro + nro_size;
	if (nro_size + 0x38 > (size_t)size || memcmp(assets, "ASET", 4) ||
	    le64(assets + 0x18) + NACP_SIZE > (size_t)size - nro_size || le64(assets + 0x20) < NACP_SIZE) {
		snprintf(message, room, "site-tile.bin has no name to change.");
		goto out;
	}
	nacp = assets + le64(assets + 0x18);
	for (size_t i = 0; i + SITE_ROOM <= nro_size; i += 16)   /* aligned(16) in main.c */
		if (!memcmp(nro + i, MARKER, 8) && !nro[i + 8]) {
			mark = nro + i;
			break;
		}
	if (!mark) {
		snprintf(message, room, "site-tile.bin has no room for the site.");
		goto out;
	}
	memset(mark + 8, 0, SITE_ROOM - 8);
	snprintf((char *)mark + 8, SITE_ROOM - 8, "%s\t%s", flags[0] ? flags : "-", url);

	/* The name in every language hbmenu may show, the site's host as its
	 * author. */
	host_of(url, host, sizeof(host));
	for (int lang = 0; lang < 16; lang++) {
		char *entry = (char *)nacp + lang * 0x300;

		memset(entry, 0, 0x300);
		snprintf(entry, 0x200, "%s", name);
		snprintf(entry + 0x200, 0x100, "%s", host);
	}

	total = nro_size + 0x38 + jpeg_len + NACP_SIZE;
	out = calloc(1, total);
	if (!out) {
		snprintf(message, room, "Out of memory.");
		goto out;
	}
	memcpy(out, nro, nro_size);
	memcpy(out + nro_size, "ASET", 4);
	put64(out + nro_size + 0x08, 0x38);                   /* the icon */
	put64(out + nro_size + 0x10, jpeg_len);
	put64(out + nro_size + 0x18, 0x38 + jpeg_len);        /* the NACP */
	put64(out + nro_size + 0x20, NACP_SIZE);
	memcpy(out + nro_size + 0x38, jpeg, jpeg_len);
	memcpy(out + nro_size + 0x38 + jpeg_len, nacp, NACP_SIZE);

	/* sdmc:/switch/<name>.nro, or <name> 2.nro and on if that is taken. */
	file_name(name, base, sizeof(base));
	snprintf(path, sizeof(path), "sdmc:/switch/%s.nro", base);
	for (int i = 2; i < 100 && !access(path, F_OK); i++)
		snprintf(path, sizeof(path), "sdmc:/switch/%s %d.nro", base, i);
	f = fopen(path, "wb");
	if (!f || fwrite(out, 1, total, f) != total) {
		if (f)
			fclose(f);
		remove(path);
		snprintf(message, room, "Could not write %s.", path + 5);
		goto out;
	}
	fclose(f);
	snprintf(message, room, "Added. Find \"%s\" in hbmenu.\nIt is %s on the SD card;\ndelete that file to remove it.",
		 name, path + 5);
	ok = 1;
out:
	free(nro);
	free(out);
	return ok;
}
