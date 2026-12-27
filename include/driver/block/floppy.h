#ifndef FLOPPY_H
#define FLOPPY_H

/* Initialize the PC floppy controller and register /dev/fd0 and /dev/fd1
 * (block devices 17 and 18).  Media is probed lazily on first access. */
void floppy_init(void);

#endif /* FLOPPY_H */
