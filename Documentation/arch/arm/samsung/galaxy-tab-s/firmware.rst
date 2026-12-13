.. SPDX-License-Identifier: GPL-2.0

===============================
Firmware files and their paths
===============================

=====================================================  ===============================================
File (under /lib/firmware)                             Source
=====================================================  ===============================================
brcm/brcmfmac4354-sdio.bin                             linux-firmware (Cypress 7.35.349.104)
brcm/brcmfmac4354-sdio.clm_blob                        linux-firmware
brcm/brcmfmac4354-sdio.samsung,klimt-wifi.txt          the tablet's stock ``/system/etc/wifi/
                                                       nvram_net.txt`` (device specific, not
                                                       redistributable)
s5p-mfc-v7.fw                                          linux-firmware (MFC video codec)
regulatory.db, regulatory.db.p7s                       wireless-regdb
=====================================================  ===============================================

Not needed:

- Touchscreen and touch key firmware: the chips run from their own flash.
- Samsung's Wi-Fi firmware ``bcmdhd_sta.bin``: loads, but is slower; it only
  works with no ``clm_blob`` present.

Needed later (from the stock system image, not redistributable):

- Bluetooth patchram for the BCM4354 (BCM4354A2 ``.hcd``).
- Audio: the WM5102 plays without firmware; only its optional DSP cores load
  firmware files.
- Cameras: the FIMC-IS firmware blobs (no mainline driver yet).

Device-specific data that lives in EFS (back it up, never write it):

- Wi-Fi MAC address (``/wifi/.mac.info``), also present in the chip OTP.
- Other factory data (on LTE models also the modem's).
