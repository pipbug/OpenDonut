// SPDX-License-Identifier: GPL-2.0
/*
 * hciprobe: minimal Bluetooth bring-up check without BlueZ userspace.
 *
 *   hciprobe [dev] [scan_seconds]     (defaults: hci0, 5 s)
 *
 * Brings the HCI device up (the driver downloads firmware on first open),
 * prints its address and Read Local Version Information, then runs a
 * passive LE scan and lists the advertisers heard with their best RSSI.
 * Talks raw HCI on an AF_BLUETOOTH socket; kernel ABI structs are declared
 * here so no BlueZ headers are needed. Built static by tools/build-kernel.sh.
 */
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define AF_BLUETOOTH_	31
#define BTPROTO_HCI	1
#define SOL_HCI		0
#define HCI_FILTER	2
#define HCI_CHANNEL_RAW	0

#define HCIDEVUP	_IOW('H', 201, int)
#define HCIGETDEVINFO	_IOR('H', 211, int)

#define HCI_COMMAND_PKT	0x01
#define HCI_EVENT_PKT	0x04
#define EVT_CMD_COMPLETE 0x0e
#define EVT_LE_META	0x3e
#define LE_ADV_REPORT	0x02

#define OP(ogf, ocf)	((uint16_t)(((ogf) << 10) | (ocf)))
#define OP_READ_LOCAL_VERSION	OP(0x04, 0x0001)
#define OP_LE_SET_SCAN_PARAMS	OP(0x08, 0x000b)
#define OP_LE_SET_SCAN_ENABLE	OP(0x08, 0x000c)
#define OP_SET_EVENT_MASK	OP(0x03, 0x0001)
#define OP_WRITE_LE_HOST	OP(0x03, 0x006d)
#define OP_LE_SET_EVENT_MASK	OP(0x08, 0x0001)
#define OP_INQUIRY		OP(0x01, 0x0001)
#define EVT_INQ_COMPLETE	0x01
#define EVT_INQ_RESULT		0x02
#define EVT_INQ_RESULT_RSSI	0x22
#define EVT_EXT_INQ_RESULT	0x2f
#define EVT_CMD_STATUS		0x0f

struct sockaddr_hci {
	sa_family_t hci_family;
	uint16_t hci_dev;
	uint16_t hci_channel;
};

struct hci_filter {
	uint32_t type_mask;
	uint32_t event_mask[2];
	uint16_t opcode;
};

struct hci_dev_stats {
	uint32_t err_rx, err_tx, cmd_tx, evt_rx, acl_tx, acl_rx, sco_tx, sco_rx,
		 byte_rx, byte_tx;
};

struct hci_dev_info {
	uint16_t dev_id;
	char name[8];
	uint8_t bdaddr[6];
	uint32_t flags;
	uint8_t type;
	uint8_t features[8];
	uint32_t pkt_type, link_policy, link_mode;
	uint16_t acl_mtu, acl_pkts, sco_mtu, sco_pkts;
	struct hci_dev_stats stat;
};

static void fmt_addr(char *out, const uint8_t *a)	/* little-endian on the wire */
{
	sprintf(out, "%02X:%02X:%02X:%02X:%02X:%02X", a[5], a[4], a[3], a[2], a[1], a[0]);
}

static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static int send_cmd(int s, uint16_t op, const void *p, uint8_t len)
{
	uint8_t b[260] = { HCI_COMMAND_PKT, op & 0xff, op >> 8, len };

	memcpy(b + 4, p, len);
	return write(s, b, 4 + len) == 4 + len ? 0 : -1;
}

/* Wait for Command Complete of op; copy its return parameters. */
static int wait_complete(int s, uint16_t op, uint8_t *ret, int max)
{
	uint8_t b[260];
	double end = now() + 2.0;

	while (now() < end) {
		struct pollfd pfd = { s, POLLIN, 0 };
		ssize_t n;

		if (poll(&pfd, 1, 200) <= 0)
			continue;
		n = read(s, b, sizeof(b));
		if (n < 7 || b[0] != HCI_EVENT_PKT || b[1] != EVT_CMD_COMPLETE)
			continue;
		if ((b[4] | b[5] << 8) != op)
			continue;
		n -= 6;
		if (n > max)
			n = max;
		memcpy(ret, b + 6, n);
		return n;
	}
	return -1;
}

int main(int argc, char **argv)
{
	int dev = 0, secs = 5, s, n, i;
	struct hci_dev_info di = { 0 };
	struct sockaddr_hci sa = { 0 };
	struct hci_filter f = { 0 };
	uint8_t r[64], b[260];
	char addr[18];
	struct { uint8_t a[6]; int rssi; } seen[128];
	int nseen = 0, nmeta = 0, nadv = 0;
	double end;

	if (argc > 1)
		sscanf(argv[1], "hci%d", &dev);
	if (argc > 2)
		secs = atoi(argv[2]);

	s = socket(AF_BLUETOOTH_, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
	if (s < 0) {
		perror("socket (CONFIG_BT?)");
		return 1;
	}

	if (ioctl(s, HCIDEVUP, dev) < 0 && errno != EALREADY) {
		perror("HCIDEVUP");
		return 1;
	}

	di.dev_id = dev;
	if (ioctl(s, HCIGETDEVINFO, &di) < 0) {
		perror("HCIGETDEVINFO");
		return 1;
	}
	fmt_addr(addr, di.bdaddr);
	printf("%s: address %s acl_mtu %u:%u\n", di.name, addr, di.acl_mtu, di.acl_pkts);

	sa.hci_family = AF_BLUETOOTH_;
	sa.hci_dev = dev;
	sa.hci_channel = HCI_CHANNEL_RAW;
	if (bind(s, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		perror("bind");
		return 1;
	}
	f.type_mask = 1u << HCI_EVENT_PKT;
	f.event_mask[0] = f.event_mask[1] = ~0u;
	setsockopt(s, SOL_HCI, HCI_FILTER, &f, sizeof(f));

	send_cmd(s, OP_READ_LOCAL_VERSION, NULL, 0);
	n = wait_complete(s, OP_READ_LOCAL_VERSION, r, sizeof(r));
	if (n >= 9 && r[0] == 0)
		printf("version: HCI %u rev 0x%04x, LMP %u subver 0x%04x, manufacturer %u\n",
		       r[1], r[2] | r[3] << 8, r[4], r[7] | r[8] << 8, r[5] | r[6] << 8);
	else
		printf("Read Local Version failed (%d, status 0x%02x)\n", n, n > 0 ? r[0] : 0);

	if (secs <= 0)
		return 0;

	/*
	 * Without bluetoothd nobody enables LE on the host side or unmasks LE
	 * events: do it here (all classic events + LE Meta; LE adv report).
	 */
	{
		uint8_t em[8] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0x1f, 0xff, 0x3f };
		uint8_t lem[8] = { 0x1f };
		uint8_t leh[2] = { 0x01, 0x00 };

		send_cmd(s, OP_SET_EVENT_MASK, em, sizeof(em));
		if (wait_complete(s, OP_SET_EVENT_MASK, r, sizeof(r)) < 1 || r[0])
			printf("Set Event Mask: status 0x%02x\n", r[0]);
		send_cmd(s, OP_WRITE_LE_HOST, leh, sizeof(leh));
		if (wait_complete(s, OP_WRITE_LE_HOST, r, sizeof(r)) < 1 || r[0])
			printf("Write LE Host Supported: status 0x%02x\n", r[0]);
		send_cmd(s, OP_LE_SET_EVENT_MASK, lem, sizeof(lem));
		if (wait_complete(s, OP_LE_SET_EVENT_MASK, r, sizeof(r)) < 1 || r[0])
			printf("LE Set Event Mask: status 0x%02x\n", r[0]);
	}

	/* classic inquiry (GIAC), ~secs s; independent of any LE setup */
	{
		uint8_t q[5] = { 0x33, 0x8b, 0x9e, 0, 0 };
		int nres = 0, done = 0;

		q[3] = secs * 100 / 128 > 0 ? secs * 100 / 128 : 1;	/* 1.28 s units */
		send_cmd(s, OP_INQUIRY, q, sizeof(q));
		printf("inquiry %.1f s...\n", q[3] * 1.28);
		end = now() + q[3] * 1.28 + 2;
		while (!done && now() < end) {
			struct pollfd pfd = { s, POLLIN, 0 };

			if (poll(&pfd, 1, 200) <= 0)
				continue;
			n = read(s, b, sizeof(b));
			if (n < 3 || b[0] != HCI_EVENT_PKT)
				continue;
			if (b[1] == EVT_CMD_STATUS && (b[5] | b[6] << 8) == OP_INQUIRY && b[3])
				{ printf("Inquiry: status 0x%02x\n", b[3]); break; }
			if (b[1] == EVT_INQ_RESULT || b[1] == EVT_INQ_RESULT_RSSI ||
			    b[1] == EVT_EXT_INQ_RESULT) {
				fmt_addr(addr, b + 4);
				printf("  classic %s%s\n", addr, b[1] == EVT_INQ_RESULT ? "" : " (rssi)");
				nres++;
			}
			if (b[1] == EVT_INQ_COMPLETE)
				done = 1;
		}
		printf("inquiry: %d response(s)%s\n", nres, done ? "" : ", no Inquiry Complete");
	}

	/* passive scan, 10 ms interval/window, public address, accept all */
	{
		uint8_t p[7] = { 0x00, 0x10, 0x00, 0x10, 0x00, 0x00, 0x00 };
		uint8_t en[2] = { 0x01, 0x00 };

		send_cmd(s, OP_LE_SET_SCAN_PARAMS, p, sizeof(p));
		if (wait_complete(s, OP_LE_SET_SCAN_PARAMS, r, sizeof(r)) < 1 || r[0])
			printf("LE Set Scan Parameters: status 0x%02x\n", r[0]);
		send_cmd(s, OP_LE_SET_SCAN_ENABLE, en, sizeof(en));
		if (wait_complete(s, OP_LE_SET_SCAN_ENABLE, r, sizeof(r)) < 1 || r[0]) {
			printf("LE Set Scan Enable failed: status 0x%02x\n", r[0]);
			return 1;
		}
	}

	printf("LE scan %d s...\n", secs);
	end = now() + secs;
	while (now() < end) {
		struct pollfd pfd = { s, POLLIN, 0 };
		uint8_t *p;
		int k, nrep;

		if (poll(&pfd, 1, 200) <= 0)
			continue;
		n = read(s, b, sizeof(b));
		if (n >= 2 && b[1] == EVT_LE_META)
			nmeta++;
		if (n < 5 || b[1] != EVT_LE_META || b[3] != LE_ADV_REPORT)
			continue;
		nrep = b[4];
		nadv += nrep;
		p = b + 5;
		for (k = 0; k < nrep && p + 10 <= b + n; k++) {
			uint8_t *a = p + 2;
			int dlen = p[8];
			int rssi = (int8_t)p[9 + dlen];

			for (i = 0; i < nseen && memcmp(seen[i].a, a, 6); i++)
				;
			if (i == nseen && nseen < 128) {
				memcpy(seen[nseen].a, a, 6);
				seen[nseen++].rssi = rssi;
			} else if (i < nseen && rssi > seen[i].rssi) {
				seen[i].rssi = rssi;
			}
			p += 10 + dlen;
		}
	}

	{
		uint8_t dis[2] = { 0x00, 0x00 };

		send_cmd(s, OP_LE_SET_SCAN_ENABLE, dis, sizeof(dis));
		wait_complete(s, OP_LE_SET_SCAN_ENABLE, r, sizeof(r));
	}

	{
		uint32_t evt0 = di.stat.evt_rx;

		if (ioctl(s, HCIGETDEVINFO, &di) == 0)
			printf("controller events during probe: %u (%d LE meta, %d adv reports)\n",
			       di.stat.evt_rx - evt0, nmeta, nadv);
	}
	printf("%d advertiser(s)\n", nseen);
	for (i = 0; i < nseen; i++) {
		fmt_addr(addr, seen[i].a);
		printf("  %s  %d dBm\n", addr, seen[i].rssi);
	}
	return 0;
}
