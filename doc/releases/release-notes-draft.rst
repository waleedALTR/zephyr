:orphan:

..
  What goes here: removed/deprecated apis, new boards, new drivers, notable
  features. If you feel like something new can be useful to a user, put it
  under "Other Enhancements" in the first paragraph, if you feel like something
  is worth mentioning in the project media (release blog post, release
  livestream) put it under "Major enhancement".
..
  If you are describing a feature or functionality, consider adding it to the
  actual project documentation rather than the release notes, so that the
  information does not get lost in time.
..
  No list of bugfixes, minor changes, those are already in the git log, this is
  not a changelog.
..
  Does the entry have a link that contains the details? Just add the link, if
  you think it needs more details, put them in the content that shows up on the
  link.
..
  Are you thinking about generating this? Don't put anything at all.
..
  Does the thing require the user to change their application? Put it on the
  migration guide instead. (TODO: move the removed APIs section in the
  migration guide)

.. _zephyr_4.6:

Zephyr 4.6.0 (Working Draft)
############################

We are pleased to announce the release of Zephyr version 4.6.0.

Major enhancements with this release include:

An overview of the changes required or recommended when migrating your application from Zephyr
v4.5.0 to Zephyr v4.6.0 can be found in the separate :ref:`migration guide<migration_4.6>`.

The following sections provide detailed lists of changes by component.

Security Vulnerability Related
******************************

API Changes
***********

..
  Only removed, deprecated and new APIs. Changes go in migration guide.

Removed APIs and options
========================

Deprecated APIs and options
===========================

New APIs and options
====================
..
  Link to new APIs here, in a group if you think it's necessary, no need to get
  fancy just list the link, that should contain the documentation. If you feel
  like you need to add more details, add them in the API documentation code
  instead.

.. zephyr-keep-sorted-start re(^\* \w) ignorecase

* Bluetooth

  * Host

    * :c:func:`bt_addr_matches_irk`

  * Services

    * :kconfig:option:`CONFIG_BT_HIDS`
    * :c:func:`bt_hids_register`
    * :c:func:`bt_hids_unregister`
    * :c:func:`bt_hids_report_set`
    * :c:func:`bt_hids_report_get`
    * :c:func:`bt_hids_send_report`

* FPGA

  * :kconfig:option:`CONFIG_FPGA_LOAD_STREAM`
  * :kconfig:option:`CONFIG_FPGA_LOAD_STREAM_BLOCK_SIZE`

* Management

  * FPGA bitstream management

    * :c:func:`fpga_mgr_load`
    * :c:struct:`fpga_mgr_loader`
    * :c:struct:`fpga_mgr_img_loader`
    * :c:struct:`fpga_mgr_fs_loader`
    * :c:func:`fpga_mgr_img_info`
    * :c:func:`fpga_mgr_img_boot_slot_set`
    * :kconfig:option:`CONFIG_FPGA_MGR`
    * :kconfig:option:`CONFIG_FPGA_MGR_LOAD_ON_BOOT`

  * MCUmgr

    * :kconfig:option:`CONFIG_MCUMGR_GRP_FPGA`

.. zephyr-keep-sorted-stop

.. _boards_added_in_zephyr_4_6:

New Boards
**********

..
  You may update this list as you contribute a new board during the release cycle, in order to make
  it visible to people who might be looking at the working draft of the release notes. However, note
  that this list will be recomputed at the time of the release, so you don't *have* to update it.
  In any case, just link the board, further details go in the board description.

.. _shields_added_in_zephyr_4_6:

New Shields
***********

..
  Same as above, this will also be recomputed at the time of the release.

New Drivers
***********

..
  Same as above, this will also be recomputed at the time of the release.
  Just link the driver, further details go in the binding description

* Firmware

  * :dtcompatible:`altr,socfpga-sdm`

* FPGA

  * :dtcompatible:`zephyr,fake-fpga`

New Samples
***********

..
  Same as above, this will also be recomputed at the time of the release.
  Just link the sample, further details go in the sample documentation itself.

* :zephyr:code-sample:`fpga-mgmt`

Libraries / Subsystems
**********************

* Bluetooth

  * Added a HID Service server (:kconfig:option:`CONFIG_BT_HIDS`), the service
    the HID Device role of the HID over GATT Profile is built on.

* Management

  * Added FPGA bitstream management (:kconfig:option:`CONFIG_FPGA_MGR`), which loads a bitstream
    from an image in a flash partition or from a file into the FPGA, from the application or at
    boot. With a driver that takes a bitstream as a stream
    (:kconfig:option:`CONFIG_FPGA_LOAD_STREAM`) the bitstream is never held in memory as a whole.

  * MCUmgr

    * Added the :ref:`FPGA management group <mcumgr_smp_group_62>`, which uploads FPGA images to
      FPGA slots, lists and erases them, loads one into the FPGA and selects the one loaded at
      boot.

Other notable changes
*********************

* Bluetooth

  * :kconfig:option:`CONFIG_BT_PRIVACY` can now be enabled in Broadcaster- and Observer-only builds,
    without :kconfig:option:`CONFIG_BT_SMP`.

..
  Any more descriptive subsystem or driver changes. Do you really want to write
  a paragraph or is it enough to link to the api/driver/Kconfig/board page above?
