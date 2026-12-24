#ifndef TLK_MCUBOOT_MSC_BOOT_DISK_H
#define TLK_MCUBOOT_MSC_BOOT_DISK_H

/**
 * @file tlk_mcuboot_msc_boot_disk.h
 * @brief USB mass storage DFU disk for the MCUboot bootloader
 */

#include <stdbool.h>

/**
 * @brief Check whether MSC DFU mode should be entered
 *
 * MSC DFU is entered when neither a primary image nor a pending swap is present,
 * or when recovery mode was requested
 *
 * @param recovery_requested True if recovery mode was requested
 * @return true if MSC DFU mode should run
 * @return false otherwise
 */
bool tlk_mcuboot_msc_dfu_should_run(bool recovery_requested);

/**
 * @brief Run the MSC DFU disk
 *
 * Returns if no host mounted the disk within the enumeration timeout and no image was committed
 */
void tlk_mcuboot_msc_dfu_run(void);

#endif /* TLK_MCUBOOT_MSC_BOOT_DISK_H */
