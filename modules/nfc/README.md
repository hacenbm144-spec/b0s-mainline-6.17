# nfc: NXP SN220

`kxnfc.c` is a small character device, `/dev/pn547`, for NXP's NFC service as shipped with LineageOS. Behaviour and ioctl
numbers follow the driver Samsung and NXP published under the GPL; the code is new.

- **Power:** supply LDO23 and the enable pin are on the power chips and are switched over ACPM.
- **Bus:** I2C address 0x28 on `hsi2c@14f40000`. `nfc.dts` adds it at run time with `kxovnfc.c`.
- **Left out on purpose:** firmware download is refused, and the secure element calls do nothing. No card payments.
- **Nothing from a card is logged.** `debug=1` prints only the three byte heads of messages.

State on 31 December 2026: a real card was read, also after a restart. After a start NFC had to be switched off and on
once in Settings before cards were seen; cause open. Cards sent by the phone (emulation) were not tested.

`load.sh show | on | off` sets the pins, adds the bus and loads the driver. It compares three phandle numbers of the running device tree
first and stops if they moved.
