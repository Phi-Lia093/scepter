#ifndef FLOPPY_H
#define FLOPPY_H

/* Initialize the PC floppy controller and register /dev/fd0 and /dev/fd1
 * (block devices 17 and 18).  Media is probed lazily on first access. */
void floppy_init(void);

/* Media update: forget cached media/format state and re-probe both drives. */
void floppy_reprobe_all(void);

/* Media type/format info (valid for drive 0..1 after detection). */
int floppy_get_total_sectors(int drive);
const char *floppy_get_format_name(int drive);

#endif /* FLOPPY_H */
