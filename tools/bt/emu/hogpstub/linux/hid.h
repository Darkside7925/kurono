#pragma once
#include <linux/kernel.h>

#define BUS_BLUETOOTH 0x05
#define HID_INPUT_REPORT 0

struct hid_device;
struct hid_ll_driver {
	int (*start)(struct hid_device *);
	void (*stop)(struct hid_device *);
	int (*open)(struct hid_device *);
	void (*close)(struct hid_device *);
	int (*parse)(struct hid_device *);
	int (*raw_request)(struct hid_device *, unsigned char, u8 *, size_t, unsigned char, int);
	int (*output_report)(struct hid_device *, u8 *, size_t);
};
struct hid_device {
	unsigned short bus;
	unsigned short vendor;
	unsigned short product;
	unsigned short version;
	char name[128];
	char phys[64];
	const struct hid_ll_driver *ll_driver;
	void *driver_data;
};
struct hid_device *hid_allocate_device(void);
int hid_add_device(struct hid_device *);
void hid_destroy_device(struct hid_device *);
int hid_parse_report(struct hid_device *, const u8 *, unsigned);
int hid_input_report(struct hid_device *, int, u8 *, size_t, int);
