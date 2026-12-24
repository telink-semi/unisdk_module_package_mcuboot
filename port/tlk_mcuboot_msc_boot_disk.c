#include "flash_map_backend/flash_map_backend.h"
#include "mcuboot_config/mcuboot_logging.h"
#include "sysflash/sysflash.h"
#include "tusb.h"

#include "bootutil/bootutil_public.h"
#include "bootutil/image.h"

#include "common/include/tlk_config_macro.h"
#include "core/include/tlk_core.h"
#include "core/include/tlk_stimer.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define TLK_MCUBOOT_MSC_SECTOR_SIZE  512U
#define TLK_MCUBOOT_MSC_CLUSTER_SIZE 4096U
#define TLK_MCUBOOT_MSC_SECTORS_PER_CLUSTER                                                        \
    (TLK_MCUBOOT_MSC_CLUSTER_SIZE / TLK_MCUBOOT_MSC_SECTOR_SIZE)

#define TLK_MCUBOOT_MSC_RESERVED_SECTORS 1U
#define TLK_MCUBOOT_MSC_ROOT_DIR_SECTORS 4U
#define TLK_MCUBOOT_MSC_DIR_ENTRY_SIZE   32U
#define TLK_MCUBOOT_MSC_ROOT_ENTRY_COUNT                                                           \
    (TLK_MCUBOOT_MSC_ROOT_DIR_SECTORS * TLK_MCUBOOT_MSC_SECTOR_SIZE /                              \
     TLK_MCUBOOT_MSC_DIR_ENTRY_SIZE)

#define TLK_MCUBOOT_MSC_DATA_BYTES   MCUBOOT_PORT_SLOT_SIZE
#define TLK_MCUBOOT_MSC_DATA_SECTORS (TLK_MCUBOOT_MSC_DATA_BYTES / TLK_MCUBOOT_MSC_SECTOR_SIZE)
#define TLK_MCUBOOT_MSC_DATA_CLUSTERS_NUM                                                          \
    (TLK_MCUBOOT_MSC_DATA_SECTORS / TLK_MCUBOOT_MSC_SECTORS_PER_CLUSTER)

#define TLK_MCUBOOT_MSC_FAT_BYTES ((((TLK_MCUBOOT_MSC_DATA_CLUSTERS_NUM + 2) * 3) + 1) / 2)
#define TLK_MCUBOOT_MSC_FAT_SECTORS                                                                \
    ((TLK_MCUBOOT_MSC_FAT_BYTES + TLK_MCUBOOT_MSC_SECTOR_SIZE - 1) / TLK_MCUBOOT_MSC_SECTOR_SIZE)

#define TLK_MCUBOOT_MSC_FAT_START_LBA  TLK_MCUBOOT_MSC_RESERVED_SECTORS
#define TLK_MCUBOOT_MSC_ROOT_START_LBA (TLK_MCUBOOT_MSC_FAT_START_LBA + TLK_MCUBOOT_MSC_FAT_SECTORS)
#define TLK_MCUBOOT_MSC_DATA_START_LBA                                                             \
    (TLK_MCUBOOT_MSC_ROOT_START_LBA + TLK_MCUBOOT_MSC_ROOT_DIR_SECTORS)
#define TLK_MCUBOOT_MSC_TOTAL_SECTORS                                                              \
    (TLK_MCUBOOT_MSC_DATA_START_LBA + TLK_MCUBOOT_MSC_DATA_SECTORS)

/* FAT12 data cluster numbers are limited to 0x002..0xFEF. */
_Static_assert(TLK_MCUBOOT_MSC_DATA_CLUSTERS_NUM <= 4084U,
               "secondary slot too large to address with FAT12 (max 4084 clusters)");

#define TLK_MCUBOOT_MSC_DIR_ENTRY_FREE    0x00U
#define TLK_MCUBOOT_MSC_DIR_ENTRY_DELETED 0xE5U
#define TLK_MCUBOOT_MSC_ATTR_ARCHIVE      0x20U
#define TLK_MCUBOOT_MSC_ATTR_LABEL_OR_DIR 0x18U
#define TLK_MCUBOOT_MSC_FAT12_EOC_MIN     0x0FF8U

#define TLK_MCUBOOT_MSC_ITF_NUM          0
#define TLK_MCUBOOT_MSC_ITF_COUNT        1
#define TLK_MCUBOOT_MSC_CONFIG_TOTAL_LEN (TUD_CONFIG_DESC_LEN + TUD_MSC_DESC_LEN)

#define TLK_MCUBOOT_MSC_EP_OUT CONFIG_TLK_USB_MSC_OUT_EP
#define TLK_MCUBOOT_MSC_EP_IN  CONFIG_TLK_USB_MSC_IN_EP

/* Full-speed USB bulk endpoints use a maximum packet size of 64 bytes.
 * CFG_TUD_MSC_EP_BUFSIZE is only a TinyUSB software buffer size. */
#define TLK_MCUBOOT_MSC_EP_PACKET_SIZE 64U

static uint8_t tlk_mcuboot_msc_boot_sector[TLK_MCUBOOT_MSC_SECTOR_SIZE]                       = {0};
static uint8_t tlk_mcuboot_msc_fat[TLK_MCUBOOT_MSC_FAT_SECTORS * TLK_MCUBOOT_MSC_SECTOR_SIZE] = {0};
static uint8_t
    tlk_mcuboot_msc_root_dir[TLK_MCUBOOT_MSC_ROOT_DIR_SECTORS * TLK_MCUBOOT_MSC_SECTOR_SIZE] = {0};
static uint8_t tlk_mcuboot_msc_written_bitmap[(TLK_MCUBOOT_MSC_DATA_CLUSTERS_NUM + 7U) / 8U] = {0};
static uint8_t tlk_mcuboot_msc_tracked_name_83[11]                                           = {0};

static bool tlk_mcuboot_msc_root_dir_is_dirty = false;

/* 0-based data cluster where the firmware image starts, or -1 if unknown.
 * The image may be allocated anywhere on the volume, so its start is
 * detected from the image header. */
static int32_t tlk_mcuboot_msc_fw_base_cluster = -1;

/* True after the current image has been marked pending.
 * Cleared when a new image upload starts. */
static bool tlk_mcuboot_msc_fw_is_committed = false;

static const struct flash_area* tlk_mcuboot_msc_slot = NULL;

static const tusb_desc_device_t tlk_mcuboot_msc_desc_device = {
    .bLength            = sizeof(tusb_desc_device_t),
    .bDescriptorType    = TUSB_DESC_DEVICE,
    .bcdUSB             = 0x0200,
    .bDeviceClass       = TUSB_CLASS_UNSPECIFIED,
    .bMaxPacketSize0    = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor           = CONFIG_TLK_USB_VENDOR_ID,
    .idProduct          = CONFIG_TLK_USB_PRODUCT_ID,
    .bcdDevice          = 0x0100,
    .iManufacturer      = 0,
    .iProduct           = 0,
    .iSerialNumber      = 0,
    .bNumConfigurations = 1,
};

static const uint8_t tlk_mcuboot_msc_desc_configuration[] = {
    TUD_CONFIG_DESCRIPTOR(1, TLK_MCUBOOT_MSC_ITF_COUNT, 0, TLK_MCUBOOT_MSC_CONFIG_TOTAL_LEN, 0x00,
                          100),
    TUD_MSC_DESCRIPTOR(TLK_MCUBOOT_MSC_ITF_NUM, 0, TLK_MCUBOOT_MSC_EP_OUT, TLK_MCUBOOT_MSC_EP_IN,
                       TLK_MCUBOOT_MSC_EP_PACKET_SIZE),
};

/* MSC DFU helper functions */

static void tlk_mcuboot_msc_put_le16(uint8_t* ptr, uint16_t value)
{
    ptr[0] = (uint8_t) value;
    ptr[1] = (uint8_t) (value >> 8);
}

static void tlk_mcuboot_msc_put_le32(uint8_t* ptr, uint32_t value)
{
    ptr[0] = (uint8_t) value;
    ptr[1] = (uint8_t) (value >> 8);
    ptr[2] = (uint8_t) (value >> 16);
    ptr[3] = (uint8_t) (value >> 24);
}

static uint16_t tlk_mcuboot_msc_get_le16(const uint8_t* ptr)
{
    return (uint16_t) ((uint16_t) ptr[0] | ((uint16_t) ptr[1] << 8));
}

static uint32_t tlk_mcuboot_msc_get_le32(const uint8_t* ptr)
{
    return (uint32_t) ptr[0] | ((uint32_t) ptr[1] << 8) | ((uint32_t) ptr[2] << 16) |
           ((uint32_t) ptr[3] << 24);
}

static bool tlk_mcuboot_msc_cluster_is_written(uint32_t cluster)
{
    return (tlk_mcuboot_msc_written_bitmap[cluster / 8U] & (uint8_t) (1U << (cluster % 8U))) != 0U;
}

static void tlk_mcuboot_msc_cluster_mark_written(uint32_t cluster)
{
    tlk_mcuboot_msc_written_bitmap[cluster / 8U] |= (uint8_t) (1U << (cluster % 8U));
}

/* Map a data-region offset to the secondary slot.
 * Returns false if the range is outside the current firmware image. */
static bool tlk_mcuboot_msc_slot_map_offset(uint32_t data_offset, uint32_t len,
                                            uint32_t* slot_offset)
{
    if (tlk_mcuboot_msc_fw_base_cluster < 0)
    {
        return false;
    }

    uint32_t base = (uint32_t) tlk_mcuboot_msc_fw_base_cluster * TLK_MCUBOOT_MSC_CLUSTER_SIZE;

    if (data_offset < base || (data_offset - base) + len > TLK_MCUBOOT_MSC_DATA_BYTES)
    {
        return false;
    }

    *slot_offset = data_offset - base;

    return true;
}

static uint8_t tlk_mcuboot_msc_char_to_upper(uint8_t c)
{
    return (c >= (uint8_t) 'a' && c <= (uint8_t) 'z')
               ? (uint8_t) (c - (uint8_t) 'a' + (uint8_t) 'A')
               : c;
}

/* Convert a NAME.EXT string to a space-padded FAT 8.3 name. */
static void tlk_mcuboot_msc_name_to_83(const char* name, uint8_t out[11])
{
    memset(out, ' ', 11);

    uint32_t in_pos  = 0;
    uint32_t out_pos = 0;

    while (name[in_pos] != '\0' && name[in_pos] != '.' && out_pos < 8U)
    {
        out[out_pos++] = tlk_mcuboot_msc_char_to_upper((uint8_t) name[in_pos]);
        in_pos++;
    }

    while (name[in_pos] != '\0' && name[in_pos] != '.')
    {
        in_pos++;
    }

    if (name[in_pos] == '.')
    {
        in_pos++;

        uint32_t ext_pos = 8U;

        while (name[in_pos] != '\0' && ext_pos < 11U)
        {
            out[ext_pos++] = tlk_mcuboot_msc_char_to_upper((uint8_t) name[in_pos]);
            in_pos++;
        }
    }
}

static void tlk_mcuboot_msc_disk_init(void)
{
    memset(tlk_mcuboot_msc_boot_sector, 0, sizeof(tlk_mcuboot_msc_boot_sector));
    memset(tlk_mcuboot_msc_fat, 0, sizeof(tlk_mcuboot_msc_fat));
    memset(tlk_mcuboot_msc_root_dir, 0, sizeof(tlk_mcuboot_msc_root_dir));
    memset(tlk_mcuboot_msc_written_bitmap, 0, sizeof(tlk_mcuboot_msc_written_bitmap));

    tlk_mcuboot_msc_root_dir_is_dirty = false;
    tlk_mcuboot_msc_fw_base_cluster   = -1;
    tlk_mcuboot_msc_fw_is_committed   = false;

    tlk_mcuboot_msc_name_to_83(TLK_TO_STR(CONFIG_TLK_MCUBOOT_USB_MSC_DFU_FILENAME),
                               tlk_mcuboot_msc_tracked_name_83);

    /* Initial root directory entry for the firmware file. */
    memcpy(&tlk_mcuboot_msc_root_dir[0], tlk_mcuboot_msc_tracked_name_83, 11);
    tlk_mcuboot_msc_root_dir[11] = TLK_MCUBOOT_MSC_ATTR_ARCHIVE;
    tlk_mcuboot_msc_put_le16(&tlk_mcuboot_msc_root_dir[26], 0);
    tlk_mcuboot_msc_put_le32(&tlk_mcuboot_msc_root_dir[28], 0);

    /* FAT12 boot sector. */
    uint8_t* bs = tlk_mcuboot_msc_boot_sector;

    bs[0] = 0xEB;
    bs[1] = 0x3C;
    bs[2] = 0x90;

    memcpy(&bs[3], "UNISDK ", 8);

    tlk_mcuboot_msc_put_le16(&bs[11], TLK_MCUBOOT_MSC_SECTOR_SIZE);
    bs[13] = TLK_MCUBOOT_MSC_SECTORS_PER_CLUSTER;
    tlk_mcuboot_msc_put_le16(&bs[14], TLK_MCUBOOT_MSC_RESERVED_SECTORS);
    bs[16] = 1;
    tlk_mcuboot_msc_put_le16(&bs[17], TLK_MCUBOOT_MSC_ROOT_ENTRY_COUNT);

    tlk_mcuboot_msc_put_le16(
        &bs[19], TLK_MCUBOOT_MSC_TOTAL_SECTORS <= 0xFFFFU ? TLK_MCUBOOT_MSC_TOTAL_SECTORS : 0U);

    bs[21] = 0xF8;
    tlk_mcuboot_msc_put_le16(&bs[22], TLK_MCUBOOT_MSC_FAT_SECTORS);

    tlk_mcuboot_msc_put_le16(&bs[24], 0);
    tlk_mcuboot_msc_put_le16(&bs[26], 64);

    tlk_mcuboot_msc_put_le32(&bs[28], 0);
    tlk_mcuboot_msc_put_le32(
        &bs[32], TLK_MCUBOOT_MSC_TOTAL_SECTORS > 0xFFFFU ? TLK_MCUBOOT_MSC_TOTAL_SECTORS : 0U);

    bs[36] = 0x80;
    bs[37] = 0x00;
    bs[38] = 0x29;

    tlk_mcuboot_msc_put_le32(&bs[39], 0x12345678);
    memcpy(&bs[43], "MCUBOOT DFU", 11);
    memcpy(&bs[54], "FAT12   ", 8);

    /* Boot sector signature. */
    bs[510] = 0x55;
    bs[511] = 0xAA;

    /* FAT12 reserved entries. */
    tlk_mcuboot_msc_fat[0] = 0xF8;
    tlk_mcuboot_msc_fat[1] = 0xFF;
    tlk_mcuboot_msc_fat[2] = 0xFF;
}

static uint16_t tlk_mcuboot_msc_fat12_get_entry(uint16_t cluster)
{
    uint32_t offset = cluster + (cluster / 2U);
    uint16_t value;

    if ((cluster & 1U) == 0U)
    {
        value = (uint16_t) tlk_mcuboot_msc_fat[offset] |
                (uint16_t) ((tlk_mcuboot_msc_fat[offset + 1U] & 0x0FU) << 8);
    }
    else
    {
        value = (uint16_t) ((uint16_t) tlk_mcuboot_msc_fat[offset] >> 4) |
                (uint16_t) ((uint16_t) tlk_mcuboot_msc_fat[offset + 1U] << 4);
    }

    return value & 0x0FFFU;
}

static bool tlk_mcuboot_msc_fat12_is_eoc(uint16_t entry)
{
    return entry >= TLK_MCUBOOT_MSC_FAT12_EOC_MIN;
}

/* Verify that the firmware occupies consecutive FAT clusters and that all
 * corresponding slot clusters were written. */
static bool tlk_mcuboot_msc_firmware_is_contiguous(uint16_t first_cluster, uint32_t file_size)
{
    uint32_t clusters_needed =
        (file_size + TLK_MCUBOOT_MSC_CLUSTER_SIZE - 1U) / TLK_MCUBOOT_MSC_CLUSTER_SIZE;

    if (clusters_needed == 0U)
    {
        return false;
    }

    uint16_t cluster = first_cluster;

    for (uint32_t i = 0; i < clusters_needed; i++)
    {
        if (!tlk_mcuboot_msc_cluster_is_written(i))
        {
            return false;
        }

        uint16_t next = tlk_mcuboot_msc_fat12_get_entry(cluster);

        if (i == clusters_needed - 1U)
        {
            return tlk_mcuboot_msc_fat12_is_eoc(next);
        }

        if (next != (uint16_t) (cluster + 1U))
        {
            return false;
        }

        cluster = next;
    }

    return false;
}

static bool tlk_mcuboot_msc_dir_entry_is_regular_file(const uint8_t* entry)
{
    /* Neither a volume label nor a directory. */
    return (entry[11] & TLK_MCUBOOT_MSC_ATTR_LABEL_OR_DIR) == 0U;
}

/* Find the root-directory file that starts at the detected firmware cluster. */
static bool tlk_mcuboot_msc_firmware_find(uint16_t* first_cluster, uint32_t* file_size)
{
    if (tlk_mcuboot_msc_fw_base_cluster < 0)
    {
        return false;
    }

    uint16_t image_cluster = (uint16_t) (tlk_mcuboot_msc_fw_base_cluster + 2);

    for (uint32_t i = 0; i < TLK_MCUBOOT_MSC_ROOT_ENTRY_COUNT; i++)
    {
        const uint8_t* entry = &tlk_mcuboot_msc_root_dir[i * TLK_MCUBOOT_MSC_DIR_ENTRY_SIZE];

        if (entry[0] == TLK_MCUBOOT_MSC_DIR_ENTRY_FREE)
        {
            break;
        }

        if (entry[0] == TLK_MCUBOOT_MSC_DIR_ENTRY_DELETED ||
            !tlk_mcuboot_msc_dir_entry_is_regular_file(entry))
        {
            continue;
        }

        uint16_t cluster = tlk_mcuboot_msc_get_le16(&entry[26]);
        uint32_t size    = tlk_mcuboot_msc_get_le32(&entry[28]);

        if (cluster == image_cluster && size != 0U)
        {
            *first_cluster = cluster;
            *file_size     = size;

            return true;
        }
    }

    return false;
}

/* Mark a complete firmware upload as pending for the next boot.
 * Returns false if the upload is not ready or cannot be committed. */
static bool tlk_mcuboot_msc_firmware_try_commit(void)
{
    uint16_t first_cluster;
    uint32_t file_size;

    if (!tlk_mcuboot_msc_firmware_find(&first_cluster, &file_size))
    {
        return false;
    }

    if (file_size > TLK_MCUBOOT_MSC_DATA_BYTES)
    {
        MCUBOOT_LOG_WRN("MSC DFU: uploaded file (%lu bytes) exceeds slot size",
                        (unsigned long) file_size);
        return false;
    }

    if (!tlk_mcuboot_msc_firmware_is_contiguous(first_cluster, file_size))
    {
        /* The directory entry may be updated before all data clusters are written. */
        return false;
    }

    struct image_header hdr;

    if (flash_area_read(tlk_mcuboot_msc_slot, 0, &hdr, sizeof(hdr)) != 0)
    {
        return false;
    }

    if (hdr.ih_magic != IMAGE_MAGIC)
    {
        MCUBOOT_LOG_WRN("%s", "MSC DFU: uploaded file has no valid image header");
        return false;
    }

    uint32_t image_size = (uint32_t) hdr.ih_hdr_size + hdr.ih_img_size;

    if (image_size == 0U || image_size > TLK_MCUBOOT_MSC_DATA_BYTES || image_size > file_size)
    {
        MCUBOOT_LOG_WRN("%s", "MSC DFU: image header size does not fit the upload");
        return false;
    }

    if (boot_set_pending(0) != 0)
    {
        MCUBOOT_LOG_ERR("%s", "MSC DFU: boot_set_pending() failed");
        return false;
    }

    MCUBOOT_LOG_INF("%s", "MSC DFU: valid image received, it will be applied on the next reset");

    return true;
}

/* Check whether the slot contains an MCUboot image header. */
static bool tlk_mcuboot_msc_slot_has_image(uint8_t flash_area_id)
{
    const struct flash_area* area;

    if (flash_area_open(flash_area_id, &area) != 0)
    {
        return false;
    }

    struct image_header hdr;
    bool                has_image =
        (flash_area_read(area, 0, &hdr, sizeof(hdr)) == 0) && (hdr.ih_magic == IMAGE_MAGIC);

    flash_area_close(area);

    return has_image;
}

/* MSC DFU driver APIs */

bool tlk_mcuboot_msc_dfu_should_run(bool recovery_requested)
{
    /* Primary image or pending swap means normal boot can proceed. */
    bool has_firmware = tlk_mcuboot_msc_slot_has_image(FLASH_AREA_IMAGE_PRIMARY(0)) ||
                        (boot_swap_type_multi(0) != BOOT_SWAP_TYPE_NONE);

    return !has_firmware || recovery_requested;
}

void tlk_mcuboot_msc_dfu_run(void)
{
    if (flash_area_open(FLASH_AREA_IMAGE_SECONDARY(0), &tlk_mcuboot_msc_slot) != 0)
    {
        return;
    }

    tlk_mcuboot_msc_disk_init();
    tud_init(0);
    tlk_core_interrupt_enable();

    uint32_t start_tick = tlk_stimer_get_tick();
    uint32_t timeout_ticks =
        (uint32_t) CONFIG_TLK_MCUBOOT_USB_MSC_DFU_TIMEOUT_MS * TLK_STIMER_TICK_1MS;

    MCUBOOT_LOG_INF("%s", "MSC DFU: enumerating as a USB mass storage disk");

    bool was_connected = false;

    while (1)
    {
        tud_task();

        /* tud_connected() becomes true after the first SETUP request. */
        bool connected = tud_connected();

        if (connected != was_connected)
        {
            was_connected = connected;
            MCUBOOT_LOG_INF("MSC DFU: host %s (first SETUP received)",
                            connected ? "reached the device" : "disconnected");
        }

        if (tlk_mcuboot_msc_root_dir_is_dirty)
        {
            tlk_mcuboot_msc_root_dir_is_dirty = false;

            if (!tlk_mcuboot_msc_fw_is_committed && tlk_mcuboot_msc_firmware_try_commit())
            {
                tlk_mcuboot_msc_fw_is_committed = true;
            }
        }

        /* Keep MSC active after commit so the update is applied on the next reset. */
        if (!tlk_mcuboot_msc_fw_is_committed && !tud_mounted() &&
            (uint32_t) (tlk_stimer_get_tick() - start_tick) > timeout_ticks)
        {
            MCUBOOT_LOG_INF(
                "MSC DFU: not mounted after timeout (SETUP seen: %s), continuing normal boot",
                connected ? "yes" : "no");
            break;
        }
    }

    /* Disconnect USB before leaving MSC mode. */
    tud_deinit(0);

    flash_area_close(tlk_mcuboot_msc_slot);
}

/* TinyUSB device callbacks */

const uint8_t* tud_descriptor_configuration_cb(uint8_t index)
{
    (void) index;

    return tlk_mcuboot_msc_desc_configuration;
}

const uint8_t* tud_descriptor_device_cb(void)
{
    return (const uint8_t*) &tlk_mcuboot_msc_desc_device;
}

/* Required by TinyUSB. */
const uint16_t* tud_descriptor_string_cb(uint8_t index, uint16_t langid)
{
    (void) index;
    (void) langid;

    return NULL;
}

void tud_mount_cb(void)
{
    MCUBOOT_LOG_INF("%s", "MSC DFU: USB mounted (host configured the device)");
}

void tud_umount_cb(void)
{
    MCUBOOT_LOG_INF("%s", "MSC DFU: USB unmounted");
}

void tud_suspend_cb(bool remote_wakeup_en)
{
    (void) remote_wakeup_en;

    MCUBOOT_LOG_INF("%s", "MSC DFU: USB suspended");
}

void tud_resume_cb(void)
{
    MCUBOOT_LOG_INF("%s", "MSC DFU: USB resumed");
}

void tud_msc_inquiry_cb(uint8_t lun, uint8_t vendor_id[8], uint8_t product_id[16],
                        uint8_t product_rev[4])
{
    (void) lun;

    memcpy(vendor_id, "TELINK", 6);
    memcpy(product_id, "McuBoot DFU Disk", 16);
    memcpy(product_rev, "1.0", 3);
}

bool tud_msc_test_unit_ready_cb(uint8_t lun)
{
    (void) lun;

    return true;
}

void tud_msc_capacity_cb(uint8_t lun, uint32_t* block_count, uint16_t* block_size)
{
    (void) lun;

    *block_count = TLK_MCUBOOT_MSC_TOTAL_SECTORS;
    *block_size  = TLK_MCUBOOT_MSC_SECTOR_SIZE;
}

bool tud_msc_is_writable_cb(uint8_t lun)
{
    (void) lun;

    return true;
}

int32_t tud_msc_read10_cb(uint8_t lun, uint32_t lba, uint32_t offset, void* buffer,
                          uint32_t bufsize)
{
    (void) lun;

    if (lba >= TLK_MCUBOOT_MSC_TOTAL_SECTORS)
    {
        return -1;
    }

    uint32_t addr      = lba * TLK_MCUBOOT_MSC_SECTOR_SIZE + offset;
    uint32_t disk_size = TLK_MCUBOOT_MSC_TOTAL_SECTORS * TLK_MCUBOOT_MSC_SECTOR_SIZE;

    if (addr + bufsize > disk_size)
    {
        return -1;
    }

    if (addr < TLK_MCUBOOT_MSC_FAT_START_LBA * TLK_MCUBOOT_MSC_SECTOR_SIZE)
    {
        memcpy(buffer, &tlk_mcuboot_msc_boot_sector[addr], bufsize);
    }
    else if (addr < TLK_MCUBOOT_MSC_ROOT_START_LBA * TLK_MCUBOOT_MSC_SECTOR_SIZE)
    {
        uint32_t fat_offset = addr - TLK_MCUBOOT_MSC_FAT_START_LBA * TLK_MCUBOOT_MSC_SECTOR_SIZE;

        memcpy(buffer, &tlk_mcuboot_msc_fat[fat_offset], bufsize);
    }
    else if (addr < TLK_MCUBOOT_MSC_DATA_START_LBA * TLK_MCUBOOT_MSC_SECTOR_SIZE)
    {
        uint32_t root_offset = addr - TLK_MCUBOOT_MSC_ROOT_START_LBA * TLK_MCUBOOT_MSC_SECTOR_SIZE;

        memcpy(buffer, &tlk_mcuboot_msc_root_dir[root_offset], bufsize);
    }
    else
    {
        uint32_t data_offset = addr - TLK_MCUBOOT_MSC_DATA_START_LBA * TLK_MCUBOOT_MSC_SECTOR_SIZE;
        uint32_t slot_offset;

        if (tlk_mcuboot_msc_slot_map_offset(data_offset, bufsize, &slot_offset) &&
            tlk_mcuboot_msc_cluster_is_written(slot_offset / TLK_MCUBOOT_MSC_CLUSTER_SIZE))
        {
            if (flash_area_read(tlk_mcuboot_msc_slot, slot_offset, buffer, bufsize) != 0)
            {
                return -1;
            }
        }
        else
        {
            /* Return zeros for unmapped or unwritten data clusters. */
            memset(buffer, 0x00, bufsize);
        }
    }

    return (int32_t) bufsize;
}

int32_t tud_msc_write10_cb(uint8_t lun, uint32_t lba, uint32_t offset, uint8_t* buffer,
                           uint32_t bufsize)
{
    (void) lun;

    if (lba >= TLK_MCUBOOT_MSC_TOTAL_SECTORS)
    {
        return -1;
    }

    uint32_t addr      = lba * TLK_MCUBOOT_MSC_SECTOR_SIZE + offset;
    uint32_t disk_size = TLK_MCUBOOT_MSC_TOTAL_SECTORS * TLK_MCUBOOT_MSC_SECTOR_SIZE;

    if (addr + bufsize > disk_size)
    {
        return -1;
    }

    if (addr < TLK_MCUBOOT_MSC_FAT_START_LBA * TLK_MCUBOOT_MSC_SECTOR_SIZE)
    {
        memcpy(&tlk_mcuboot_msc_boot_sector[addr], buffer, bufsize);
    }
    else if (addr < TLK_MCUBOOT_MSC_ROOT_START_LBA * TLK_MCUBOOT_MSC_SECTOR_SIZE)
    {
        uint32_t fat_offset = addr - TLK_MCUBOOT_MSC_FAT_START_LBA * TLK_MCUBOOT_MSC_SECTOR_SIZE;

        memcpy(&tlk_mcuboot_msc_fat[fat_offset], buffer, bufsize);
    }
    else if (addr < TLK_MCUBOOT_MSC_DATA_START_LBA * TLK_MCUBOOT_MSC_SECTOR_SIZE)
    {
        uint32_t root_offset = addr - TLK_MCUBOOT_MSC_ROOT_START_LBA * TLK_MCUBOOT_MSC_SECTOR_SIZE;

        memcpy(&tlk_mcuboot_msc_root_dir[root_offset], buffer, bufsize);

        /* Directory updates may indicate that the file copy has completed. */
        tlk_mcuboot_msc_root_dir_is_dirty = true;
    }
    else
    {
        uint32_t data_offset = addr - TLK_MCUBOOT_MSC_DATA_START_LBA * TLK_MCUBOOT_MSC_SECTOR_SIZE;

        /* Detect the firmware start by its image magic and reset upload tracking. */
        if ((data_offset % TLK_MCUBOOT_MSC_CLUSTER_SIZE) == 0U && bufsize >= 4U &&
            tlk_mcuboot_msc_get_le32(buffer) == IMAGE_MAGIC)
        {
            tlk_mcuboot_msc_fw_base_cluster =
                (int32_t) (data_offset / TLK_MCUBOOT_MSC_CLUSTER_SIZE);
            tlk_mcuboot_msc_fw_is_committed = false;
            memset(tlk_mcuboot_msc_written_bitmap, 0, sizeof(tlk_mcuboot_msc_written_bitmap));

            MCUBOOT_LOG_INF("MSC DFU: image header written at disk cluster %lu",
                            (unsigned long) tlk_mcuboot_msc_fw_base_cluster + 2U);
        }

        uint32_t slot_offset;

        if (!tlk_mcuboot_msc_slot_map_offset(data_offset, bufsize, &slot_offset))
        {
            /* Ignore writes that are not part of the firmware image. */
            return (int32_t) bufsize;
        }

        uint32_t slot_cluster = slot_offset / TLK_MCUBOOT_MSC_CLUSTER_SIZE;

        if (!tlk_mcuboot_msc_cluster_is_written(slot_cluster))
        {
            if (flash_area_erase(tlk_mcuboot_msc_slot,
                                 slot_cluster * TLK_MCUBOOT_MSC_CLUSTER_SIZE,
                                 TLK_MCUBOOT_MSC_CLUSTER_SIZE) != 0)
            {
                return -1;
            }

            tlk_mcuboot_msc_cluster_mark_written(slot_cluster);
        }

        if (flash_area_write(tlk_mcuboot_msc_slot, slot_offset, buffer, bufsize) != 0)
        {
            return -1;
        }
    }

    return (int32_t) bufsize;
}

bool tud_msc_start_stop_cb(uint8_t lun, uint8_t power_condition, bool start, bool load_eject)
{
    (void) lun;
    (void) power_condition;
    (void) start;
    (void) load_eject;

    return true;
}

int32_t tud_msc_scsi_cb(uint8_t lun, const uint8_t scsi_cmd[16], void* buffer, uint16_t bufsize)
{
    (void) lun;
    (void) scsi_cmd;
    (void) buffer;
    (void) bufsize;

    return -1;
}
