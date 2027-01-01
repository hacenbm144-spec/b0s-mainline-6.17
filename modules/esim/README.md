# Built-in eSIM

State of 1 January 2027, kernel 6.17, one phone, all with the **real** eSIM chip:

| Step | Result |
|---|---|
| SIM 2 from the card tray to the eSIM and back | works, SIM 1 stays ready |
| still on the eSIM after a restart | works |
| [OpenEUICC](https://gitea.angry.im/PeterCxy/OpenEUICC) 1.7.1 reads the chip | works |
| download, switch on, switch off and delete a profile | works with a free public test profile |
| the phone loads the profile as SIM 2 | works, after the slot was switched to the tray and back |
| calls or data over an eSIM plan | **not tested**: the test profile found no network |

**Why it did not work before.** The phone has one place for SIM 2: the second card *or* the eSIM. Samsung's RIL contains
the switch sequence, but on LineageOS nothing starts it. The Galaxy S21 (Exynos) has the same fault, and
**Macktherealonereally** solved it there with a small library that takes over `SimManager::DoSetSlotMapping` (pull request 5
of the exy2100 device tree, Apache-2.0). The same source works here: the offsets it uses are the same in the S22 library.
That source is not copied here, only built into the LineageOS `libsec-ril.so` wrapper.

- `KxSim.java`: `status`, `esim` or `tray`, run with `app_process`. Prints no card numbers.
- `post-fs-data.sh` and `service.sh`: put the library and the app in place and switch themselves off after a start that
  did not finish. The library and the app are **not** included.

**Two things that cost time**

- OpenEUICC must send long pieces. With "Most Compatible" (63 bytes) the chip answers questions but refuses to store a
  profile (`es10b_load_bound_profile_package -1`). Settings, tap the version seven times, Developer Options, ES10x MSS:
  **High Efficiency**, then restart the app.
- After switching a profile the app says that the modem refused to refresh. Airplane mode was not enough; switching the slot
  to the tray and back was.

The app fills in the phone's IMEI for a download. The field is optional: the test download worked with it empty.
