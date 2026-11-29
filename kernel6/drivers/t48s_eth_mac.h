/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The phone's own MAC address, from U-Boot's environment (drivers/t48s_eth.c).
 * Plain functions with no kernel dependencies, so that tools/test-ethaddr.sh
 * can run them on a PC.
 *
 * Yealink's U-Boot hands the address to Yealink's kernel as eth=$(ethaddr) on
 * the command line, but our kernel's command line comes from its device tree,
 * so U-Boot's is never read. The address is where U-Boot keeps it: ethaddr in
 * its environment, the first 4 KB of the first block of the "env" partition
 * (the block the flash driver also checks, t48s_nand_layout.h). Bytes 0 to 3
 * are the CRC-32, little-endian, of bytes 4 to 4095; from byte 4 "name=value"
 * strings, each ending in a zero byte, and one more zero byte after the last.
 */
#ifndef T48S_ETH_MAC_H
#define T48S_ETH_MAC_H

#define T48S_ETHENV_LEN		0x1000

/* why t48s_ethenv_mac() found no address */
#define T48S_ETHENV_OK		0
#define T48S_ETHENV_SHORT	1	/* not one environment block */
#define T48S_ETHENV_CRC		2	/* CRC wrong: erased, or not an environment */
#define T48S_ETHENV_UNTERM	3	/* the list runs off the block */
#define T48S_ETHENV_NONE	4	/* no ethaddr */
#define T48S_ETHENV_BAD		5	/* ethaddr is not an address a host may have */

static const char *const t48s_ethenv_why[] = {
	"ok", "not one environment block", "CRC wrong", "environment not terminated",
	"no ethaddr", "ethaddr is not a usable address",
};

/* U-Boot's CRC-32 (zlib's) */
static unsigned int t48s_ethenv_crc32(const unsigned char *p, unsigned long n)
{
	unsigned int c = 0xffffffffu;
	int k;

	while (n--) {
		c ^= *p++;
		for (k = 0; k < 8; k++)
			c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1)));
	}
	return ~c;
}

static int t48s_ethenv_hex(unsigned char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

/* exactly "xx:xx:xx:xx:xx:xx" (n bytes, either case) into mac; 1 if so */
static int t48s_ethenv_parse(const unsigned char *s, unsigned long n, unsigned char *mac)
{
	int i, hi, lo;

	if (n != 17)
		return 0;
	for (i = 0; i < 6; i++) {
		hi = t48s_ethenv_hex(s[3 * i]);
		lo = t48s_ethenv_hex(s[3 * i + 1]);
		if (hi < 0 || lo < 0 || (i < 5 && s[3 * i + 2] != ':'))
			return 0;
		mac[i] = (unsigned char)(hi << 4 | lo);
	}
	return 1;
}

/*
 * env: the first len bytes of the env partition. T48S_ETHENV_OK with the
 * address in mac (6 bytes) if the block passes its CRC and its first ethaddr
 * is a unicast address other than all zeros; else why not.
 */
static int t48s_ethenv_mac(const unsigned char *env, unsigned long len, unsigned char *mac)
{
	unsigned long i, n;
	unsigned char m[6];

	if (!env || len != T48S_ETHENV_LEN)
		return T48S_ETHENV_SHORT;
	if ((env[0] | env[1] << 8 | env[2] << 16 | (unsigned int)env[3] << 24) !=
	    t48s_ethenv_crc32(env + 4, len - 4))
		return T48S_ETHENV_CRC;
	for (i = 4; i < len && env[i]; i += n + 1) {
		for (n = 0; i + n < len && env[i + n]; n++)
			;
		if (i + n >= len)
			return T48S_ETHENV_UNTERM;
		if (n < 8 || env[i] != 'e' || env[i + 1] != 't' || env[i + 2] != 'h' ||
		    env[i + 3] != 'a' || env[i + 4] != 'd' || env[i + 5] != 'd' ||
		    env[i + 6] != 'r' || env[i + 7] != '=')
			continue;
		if (!t48s_ethenv_parse(env + i + 8, n - 8, m) || (m[0] & 1) ||
		    !(m[0] | m[1] | m[2] | m[3] | m[4] | m[5]))
			return T48S_ETHENV_BAD;
		for (n = 0; n < 6; n++)
			mac[n] = m[n];
		return T48S_ETHENV_OK;
	}
	if (i >= len)
		return T48S_ETHENV_UNTERM;
	return T48S_ETHENV_NONE;
}

#endif
