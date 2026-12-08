.. _mcumgr_smp_group_62:

FPGA Management Group
#####################

The FPGA management group stores FPGA images in the FPGA slots of a device and loads them into
the FPGA. The FPGA slots are the flash partitions with the devicetree node labels
``fpga_slot0_partition`` to ``fpga_slot3_partition``; they are separate from the application
image slots of the :ref:`image management group <mcumgr_smp_group_1>`. An FPGA image is a
bitstream in the MCUboot image format, as written by ``imgtool``, with a SHA-256 TLV and, among
its protected TLVs, the custom TLV of type ``0x4650`` that marks it as an FPGA image
(``imgtool sign --custom-tlv 0x4650 0x00``). An image without that TLV, such as an application
image, is not accepted as an FPGA image.

The group is enabled with :kconfig:option:`CONFIG_MCUMGR_GRP_FPGA` and defines the following
commands:

.. table::
    :align: center

    +----------------+------------------------------+
    | ``Command ID`` | Command description          |
    +================+==============================+
    | ``0``          | FPGA image upload            |
    +----------------+------------------------------+
    | ``1``          | FPGA slot list               |
    +----------------+------------------------------+
    | ``2``          | FPGA slot erase              |
    +----------------+------------------------------+
    | ``3``          | FPGA load                    |
    +----------------+------------------------------+
    | ``4``          | FPGA status                  |
    +----------------+------------------------------+
    | ``5``          | FPGA boot slot               |
    +----------------+------------------------------+

In case of error, the response to any of the commands takes the form:

.. tabs::

   .. group-tab:: SMP version 2

      .. code-block:: none

          {
              (str)"err" : {
                  (str)"group"    : (uint)
                  (str)"rc"       : (uint)
              }
          }

   .. group-tab:: SMP version 1

      .. code-block:: none

          {
              (str)"rc"       : (int)
          }

where:

.. table::
    :align: center

    +------------------+-------------------------------------------------------------------------+
    | "err" -> "group" | :c:enum:`mcumgr_group_t` group of the group-based error code. Only      |
    |                  | appears if an error is returned when using SMP version 2.               |
    +------------------+-------------------------------------------------------------------------+
    | "err" -> "rc"    | :c:enum:`fpga_mgmt_grp_err_code_t` group-based error code. Only appears |
    |                  | if non-zero (error condition) when using SMP version 2.                 |
    +------------------+-------------------------------------------------------------------------+
    | "rc"             | :c:enum:`mcumgr_err_t` only appears if non-zero (error condition) when  |
    |                  | using SMP version 1 or for SMP errors when using SMP version 2.         |
    +------------------+-------------------------------------------------------------------------+

FPGA image upload
*****************

The command writes an FPGA image to an FPGA slot, one chunk per request. With
:kconfig:option:`CONFIG_STREAM_FLASH_ERASE`, which the group enables by default, the slot is
erased as the image is written. When the last chunk is written, the image header and the TLV area
are checked, and with :kconfig:option:`CONFIG_FPGA_MGR_LOADER_IMG_VERIFY_SHA256` the image hash.
An image that fails the check is reported with an error.

With :kconfig:option:`CONFIG_FPGA_MGR_LOADER_IMG_BOOT_SLOT` and more than one FPGA slot, an upload
to the slot loaded at boot is refused while that slot holds an image, so the image a device boots
with is not lost to an upload that fails. The image is uploaded to another slot, which is then
selected with the FPGA boot slot command.

FPGA image upload request
=========================

FPGA image upload request header fields:

.. table::
    :align: center

    +--------+--------------+----------------+
    | ``OP`` | ``Group ID`` | ``Command ID`` |
    +========+==============+================+
    | ``2``  | ``62``       | ``0``          |
    +--------+--------------+----------------+

CBOR data of request:

.. code-block:: none

    {
        (str,opt)"slot"     : (uint)
        (str)"off"          : (uint)
        (str,opt)"len"      : (uint)
        (str)"data"         : (byte str)
    }

where:

.. table::
    :align: center

    +---------+-----------------------------------------------------------------------------------+
    | "slot"  | FPGA slot number, 0 when the field is not present.                                |
    +---------+-----------------------------------------------------------------------------------+
    | "off"   | offset of the chunk in the image. A request with offset 0 starts a new upload and |
    |         | its data must hold the whole image header.                                        |
    +---------+-----------------------------------------------------------------------------------+
    | "len"   | length of the image in bytes; required when "off" is 0, ignored otherwise.        |
    +---------+-----------------------------------------------------------------------------------+
    | "data"  | image data to write at the offset.                                                |
    +---------+-----------------------------------------------------------------------------------+

FPGA image upload response
==========================

FPGA image upload response header fields:

.. table::
    :align: center

    +--------+--------------+----------------+
    | ``OP`` | ``Group ID`` | ``Command ID`` |
    +========+==============+================+
    | ``3``  | ``62``       | ``0``          |
    +--------+--------------+----------------+

CBOR data of successful response:

.. code-block:: none

    {
        (str)"off"          : (uint)
    }

where:

.. table::
    :align: center

    +---------+-----------------------------------------------------------------------------------+
    | "off"   | offset of the next chunk the device expects. A chunk at another offset is not     |
    |         | written and the response gives the offset to resume from, which is 0 when no      |
    |         | upload to the slot is in progress. The upload is complete when the offset equals  |
    |         | the image length.                                                                 |
    +---------+-----------------------------------------------------------------------------------+

FPGA slot list
**************

The command lists the FPGA slots of the device and the images they hold. The image hash is
reported as stored in the image and is not checked by this command.

FPGA slot list request
======================

FPGA slot list request header fields:

.. table::
    :align: center

    +--------+--------------+----------------+
    | ``OP`` | ``Group ID`` | ``Command ID`` |
    +========+==============+================+
    | ``0``  | ``62``       | ``1``          |
    +--------+--------------+----------------+

The command sends an empty CBOR map as data.

FPGA slot list response
=======================

FPGA slot list response header fields:

.. table::
    :align: center

    +--------+--------------+----------------+
    | ``OP`` | ``Group ID`` | ``Command ID`` |
    +========+==============+================+
    | ``1``  | ``62``       | ``1``          |
    +--------+--------------+----------------+

CBOR data of successful response:

.. code-block:: none

    {
        (str)"slots" : [
            {
                (str)"slot"         : (uint)
                (str)"boot"         : (bool)
                (str,opt)"version"  : (str)
                (str,opt)"len"      : (uint)
                (str,opt)"hash"     : (byte str)
            }
            ...
        ]
    }

where:

.. table::
    :align: center

    +-----------+---------------------------------------------------------------------------------+
    | "slot"    | FPGA slot number.                                                               |
    +-----------+---------------------------------------------------------------------------------+
    | "boot"    | true for the slot :kconfig:option:`CONFIG_FPGA_MGR_LOAD_ON_BOOT` loads at boot: |
    |           | the slot stored with the FPGA boot slot command or, when none is stored, the    |
    |           | slot of the ``zephyr,fpga-bitstream-partition`` chosen node.                    |
    +-----------+---------------------------------------------------------------------------------+
    | "version" | image version, "major.minor.revision.build". Only appears, as "len" and "hash", |
    |           | when the slot holds a valid image header and TLV area.                          |
    +-----------+---------------------------------------------------------------------------------+
    | "len"     | bitstream length in bytes, without the image header and the TLV area.           |
    +-----------+---------------------------------------------------------------------------------+
    | "hash"    | SHA-256 hash of the image, from its TLV area.                                   |
    +-----------+---------------------------------------------------------------------------------+

FPGA slot erase
***************

The command erases an FPGA slot, unless the slot is erased already. With
:kconfig:option:`CONFIG_MCUMGR_GRP_FPGA_ERASE_HEADER_ONLY` it erases only the start of the slot,
which holds the image header: this invalidates the image and leaves the bitstream in the flash.
The FPGA keeps its configuration. The erase of a large slot can take a long time, and the
response is sent once it is complete.

With :kconfig:option:`CONFIG_FPGA_MGR_LOADER_IMG_BOOT_SLOT` and more than one FPGA slot, the slot
loaded at boot is not erased while it holds an image. Another slot has to be selected with the
FPGA boot slot command first.

FPGA slot erase request
=======================

FPGA slot erase request header fields:

.. table::
    :align: center

    +--------+--------------+----------------+
    | ``OP`` | ``Group ID`` | ``Command ID`` |
    +========+==============+================+
    | ``2``  | ``62``       | ``2``          |
    +--------+--------------+----------------+

CBOR data of request:

.. code-block:: none

    {
        (str,opt)"slot"     : (uint)
    }

where:

.. table::
    :align: center

    +---------+-----------------------------------------------------------------------------------+
    | "slot"  | FPGA slot number, 0 when the field is not present.                                |
    +---------+-----------------------------------------------------------------------------------+

FPGA slot erase response
========================

FPGA slot erase response header fields:

.. table::
    :align: center

    +--------+--------------+----------------+
    | ``OP`` | ``Group ID`` | ``Command ID`` |
    +========+==============+================+
    | ``3``  | ``62``       | ``2``          |
    +--------+--------------+----------------+

The command sends an empty CBOR map as data if successful.

FPGA load
*********

The command loads the image in an FPGA slot into the FPGA of the ``zephyr,fpga`` chosen node.
The image is checked before the FPGA is touched, including its major version against
:kconfig:option:`CONFIG_FPGA_MGR_LOADER_IMG_VERSION_MAJOR`. The response is sent once the FPGA is
configured, which can take seconds; the client must allow for this in its response timeout.

FPGA load request
=================

FPGA load request header fields:

.. table::
    :align: center

    +--------+--------------+----------------+
    | ``OP`` | ``Group ID`` | ``Command ID`` |
    +========+==============+================+
    | ``2``  | ``62``       | ``3``          |
    +--------+--------------+----------------+

CBOR data of request:

.. code-block:: none

    {
        (str,opt)"slot"     : (uint)
    }

where:

.. table::
    :align: center

    +---------+-----------------------------------------------------------------------------------+
    | "slot"  | FPGA slot number, 0 when the field is not present.                                |
    +---------+-----------------------------------------------------------------------------------+

FPGA load response
==================

FPGA load response header fields:

.. table::
    :align: center

    +--------+--------------+----------------+
    | ``OP`` | ``Group ID`` | ``Command ID`` |
    +========+==============+================+
    | ``3``  | ``62``       | ``3``          |
    +--------+--------------+----------------+

The command sends an empty CBOR map as data if successful.

FPGA status
***********

The command reads the state of the FPGA of the ``zephyr,fpga`` chosen node.

FPGA status request
===================

FPGA status request header fields:

.. table::
    :align: center

    +--------+--------------+----------------+
    | ``OP`` | ``Group ID`` | ``Command ID`` |
    +========+==============+================+
    | ``0``  | ``62``       | ``4``          |
    +--------+--------------+----------------+

The command sends an empty CBOR map as data.

FPGA status response
====================

FPGA status response header fields:

.. table::
    :align: center

    +--------+--------------+----------------+
    | ``OP`` | ``Group ID`` | ``Command ID`` |
    +========+==============+================+
    | ``1``  | ``62``       | ``4``          |
    +--------+--------------+----------------+

CBOR data of successful response:

.. code-block:: none

    {
        (str)"active"       : (bool)
        (str)"info"         : (str)
    }

where:

.. table::
    :align: center

    +----------+----------------------------------------------------------------------------------+
    | "active" | true when the FPGA is configured and running.                                    |
    +----------+----------------------------------------------------------------------------------+
    | "info"   | description of the FPGA given by its driver; empty when the driver has none.     |
    +----------+----------------------------------------------------------------------------------+

FPGA boot slot
**************

The command selects the FPGA slot that :kconfig:option:`CONFIG_FPGA_MGR_LOAD_ON_BOOT` loads at
boot. The image in the slot, including its major version and, with
:kconfig:option:`CONFIG_FPGA_MGR_LOADER_IMG_VERIFY_SHA256`, its hash, is checked first, and the
slot number is then stored in the ``fpga_mgr/boot_slot`` key of the
:ref:`settings <settings_api>`. The FPGA keeps its configuration; the slot is loaded from the next
boot on. Until a slot is stored, the partition of the ``zephyr,fpga-bitstream-partition`` chosen
node is loaded.

The command is available with :kconfig:option:`CONFIG_FPGA_MGR_LOADER_IMG_BOOT_SLOT`.

FPGA boot slot request
======================

FPGA boot slot request header fields:

.. table::
    :align: center

    +--------+--------------+----------------+
    | ``OP`` | ``Group ID`` | ``Command ID`` |
    +========+==============+================+
    | ``2``  | ``62``       | ``5``          |
    +--------+--------------+----------------+

CBOR data of request:

.. code-block:: none

    {
        (str,opt)"slot"     : (uint)
    }

where:

.. table::
    :align: center

    +---------+-----------------------------------------------------------------------------------+
    | "slot"  | FPGA slot number, 0 when the field is not present.                                |
    +---------+-----------------------------------------------------------------------------------+

FPGA boot slot response
=======================

FPGA boot slot response header fields:

.. table::
    :align: center

    +--------+--------------+----------------+
    | ``OP`` | ``Group ID`` | ``Command ID`` |
    +========+==============+================+
    | ``3``  | ``62``       | ``5``          |
    +--------+--------------+----------------+

The command sends an empty CBOR map as data if successful.
