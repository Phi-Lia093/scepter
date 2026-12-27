#ifndef FS_ISO9660_H
#define FS_ISO9660_H

/* =========================================================================
 * ISO 9660 (ECMA-119) read-only filesystem driver.
 *
 * Registers the "iso9660" filesystem type.  Only the basic Primary Volume
 * Descriptor format is supported: Joliet, Rock Ridge and supplementary
 * volume descriptors are ignored, and the driver has no write operations.
 * ========================================================================= */

/** Register the ISO 9660 filesystem driver (called at boot). */
void iso9660_init(void);

#endif /* FS_ISO9660_H */
