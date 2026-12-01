// HID controller configuration loader.
#include <gccore.h>
#include <ogc/usb.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "exi.h"
#include "HID.h"
#include "menu.h"
#include "usb_ogc.h"
#include "ff_utf8.h"

#define HID_STATUS 0xD3003440
#define HID_CHANGE (HID_STATUS+4)
#define HID_CFG_SIZE (HID_STATUS+8)

#define HID_CFG_FILE 0x93003460

void HIDUpdateRegisters()
{
	if(*(vu32*)HID_CHANGE == 0)
		return;
	unsigned int DeviceVID = *(vu32*)HID_CHANGE;
	unsigned int DevicePID = *(vu32*)HID_CFG_SIZE;
	gprintf("Trying to get VID%04x PID%04x\n", DeviceVID, DevicePID);

	/* I hope this covers all possible ini files */
	char file_sd[40];
	char file_usb[40];
	snprintf(file_sd, sizeof(file_sd), "sd:/controllers/%04X_%04X.ini", DeviceVID, DevicePID);
	snprintf(file_usb, sizeof(file_usb), "usb:/controllers/%04X_%04X.ini", DeviceVID, DevicePID);

	const char *const filenames[6] =
	{
		file_sd, file_usb,
		"sd:/controller.ini",
		"sd:/controller.ini.ini",
		"usb:/controller.ini",
		"usb:/controller.ini.ini"
	};

	int i;
	FIL f;
	FRESULT res = FR_DISK_ERR;
	for (i = 0; i < 6; i++)
	{
		res = f_open_char(&f, filenames[i], FA_READ|FA_OPEN_EXISTING);
		if (res == FR_OK)
			break;
	}

	if (res == FR_OK)
	{
		size_t fsize = f.obj.objsize;
		UINT read;
		f_read(&f, (void*)HID_CFG_FILE, fsize, &read);
		DCFlushRange((void*)HID_CFG_FILE, fsize);
		f_close(&f);
		*(vu32*)HID_CFG_SIZE = fsize;
	}
	else
	{
		// No controller configuration file.
		*(vu32*)HID_CFG_SIZE = 0;
	}

	*(vu32*)HID_CHANGE = 0;
}

// Xbox 360 wired pad handoff to the kernel (kernel reads 0x132C2200).
//
// The kernel cannot enumerate /dev/usb/ven itself: a GetDeviceChange plus
// AttachFinish on a second handle re-attaches every ven device, which resets
// the HDD that was just handed over and hangs f_mount. So the pad is resumed
// and configured here, where ven is ours, and only its device id travels to
// the kernel — exactly how usbstorage hands over the disk at 0x932C1000.
#define XBOX360_HANDOFF 0x932C2200

typedef struct
{
	u32 valid;
	s32 device_id;
	u32 ep_in;
	u32 ep_out;
	u32 max_packet;
} xbox360_handoff_data;

static u8 xbox360_led_buf[32] ATTRIBUTE_ALIGN(32);

void HIDSetupXbox360(void)
{
	xbox360_handoff_data *d = (xbox360_handoff_data*)XBOX360_HANDOFF;
	usb_device_entry devs[32];
	usb_devdesc udd;
	u8 count = 0;
	u32 matches = 0, probed = 0;
	u32 ep_in = 0, ep_out = 0, max_packet = 0;
	s32 chosen = 0, led_ret = 0x7FFF, desc_ret = 0x7FFF;
	int i, iConf, iInterface, iEp;
	char status[160];

	memset(d, 0, 32);
	DCFlushRange(d, 32);

	// ponytail: every early exit prints, none are silent. A blank screen here
	// used to mean three different things; now the console always says which.
	if (!USB_OGC_VenIsReady())
	{
		ShowMessageScreen("360 pad: /dev/usb/ven not ready");
		sleep(4);
		return;
	}

	// ponytail: hubs enumerate children slower than a direct port. One shot
	// GetDeviceList often races the pad; wait ~3s before giving up.
	{
		s32 list_ret = 0;
		int attempt;

		for (attempt = 0; attempt < 12; attempt++)
		{
			memset(devs, 0, sizeof(devs));
			count = 0;
			matches = 0;
			list_ret = USB_OGC_GetDeviceList(devs, 32, 0, &count);
			if (list_ret < 0)
			{
				snprintf(status, sizeof(status), "360 pad: GetDeviceList failed: %d", (int)list_ret);
				ShowMessageScreen(status);
				sleep(4);
				return;
			}
			for (i = 0; i < count; i++)
			{
				if (devs[i].vid == 0x045e && devs[i].pid == 0x028e)
					matches++;
			}
			if (matches > 0)
				break;
			usleep(250000);
		}

		if (matches == 0)
		{
			char extra[96] = "";
			for (i = 0; i < count && i < 3; i++)
			{
				char one[32];
				snprintf(one, sizeof(one), " %04X:%04X", devs[i].vid, devs[i].pid);
				strncat(extra, one, sizeof(extra) - strlen(extra) - 1);
			}
			snprintf(status, sizeof(status), "360 pad: not in ven list (%u devices:%s)",
				(unsigned)count, extra);
			ShowMessageScreen(status);
			sleep(4);
			return;
		}
	}

	// IOS exposes every interface of the pad as its own device entry, so there
	// are several 045e:028e ids and only one of them is the gamepad. Probing
	// each one is the only way to tell them apart.
	for (i = 0; i < count && ep_in == 0; i++)
	{
		s32 dev_id, fd = -1;

		if (devs[i].vid != 0x045e || devs[i].pid != 0x028e)
			continue;
		dev_id = devs[i].device_id;
		probed++;

		if (USB_OGC_OpenDevice(dev_id, 0x045e, 0x028e, &fd) < 0)
			continue;
		desc_ret = USB_OGC_GetDescriptors(fd, &udd);
		if (desc_ret < 0)
			continue;

		for (iConf = 0; iConf < udd.bNumConfigurations && ep_in == 0; iConf++)
		{
			usb_configurationdesc *ucd = &udd.configurations[iConf];
			for (iInterface = 0; iInterface < ucd->bNumInterfaces && ep_in == 0; iInterface++)
			{
				usb_interfacedesc *uid = &ucd->interfaces[iInterface];
				u32 in = 0, out = 0, mp = 0;

				// Match upstream Nintendont-XBOX360 exactly: identify the
				// gamepad interface solely by its 0x81 IN endpoint, not by
				// class/protocol. Those fields vary across 360 pad clones;
				// the endpoint address does not.
				for (iEp = 0; iEp < uid->bNumEndpoints; iEp++)
				{
					usb_endpointdesc *ued = &uid->endpoints[iEp];
					if (ued->bEndpointAddress == 0x81)
					{
						in = ued->bEndpointAddress;
						mp = ued->wMaxPacketSize;
					}
					else if (!(ued->bEndpointAddress & USB_ENDPOINT_IN))
						out = ued->bEndpointAddress;
				}
				if (in != 0)
				{
					ep_in = in;
					ep_out = out;
					max_packet = mp;
					chosen = dev_id;
				}
			}
		}
		USB_OGC_FreeDescriptors(&udd);
	}

	if (ep_in != 0)
	{
		// ponytail: deliberately no SET_CONFIGURATION. IOS configured the pad
		// while enumerating it, and a device-wide request makes IOS re-attach
		// every ven device, which resets the HDD we are about to hand over.
		// Upstream also hardcodes 20: the descriptor advertises 32 but the
		// pad only ever sends 20-byte reports.
		max_packet = 20;

		if (ep_out != 0)
		{
			memset(xbox360_led_buf, 0, sizeof(xbox360_led_buf));
			xbox360_led_buf[0] = 0x01;
			xbox360_led_buf[1] = 0x03;
			xbox360_led_buf[2] = 0x06;
			led_ret = USB_OGC_WriteIntrMsg(chosen, ep_out, 3, xbox360_led_buf);
		}

		d->valid = 1;
		d->device_id = chosen;
		d->ep_in = ep_in;
		d->ep_out = ep_out;
		d->max_packet = max_packet;
		DCFlushRange(d, 32);

		snprintf(status, sizeof(status), "360 pad: id=%d ep=%02X/%02X mp=%u led=%d",
			(int)chosen, (unsigned)ep_in, (unsigned)ep_out,
			(unsigned)max_packet, (int)led_ret);
	}
	else
	{
		snprintf(status, sizeof(status), "360 pad: %u ids, %u probed, desc=%d, no XInput iface",
			(unsigned)matches, (unsigned)probed, (int)desc_ret);
	}

	// Temporary: the next boot has to tell us which step failed instead of
	// leaving us guessing on hardware we cannot emulate.
	ShowMessageScreen(status);
	sleep(4);
}
