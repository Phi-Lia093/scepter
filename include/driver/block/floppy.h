#ifndef FLOPPY_H
#define FLOPPY_H

/* Initialize the PC floppy controller and register /dev/fd0 (block dev 17). */
void floppy_init(void);

#endif /* FLOPPY_H */
