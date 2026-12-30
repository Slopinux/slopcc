/* slopcc -c: running the slopas of slopcc's own directory (driver.c). */
#ifndef SLOPCC_DRIVER_H
#define SLOPCC_DRIVER_H

/* The most bytes of code and data that slopas puts into one object. */
#define DRIVER_MAX_BYTES (256u * 1024u * 1024u)

/* A new anonymous file in memory; its descriptor, or -1 after a message. */
int driver_memory_file(void);

/* Runs slopas on the assembly in asm_fd, which writes the object into obj_fd; `input` is
 * the C source, for messages. 0, or -1 after a message. */
int driver_assemble(const char *input, int asm_fd, int obj_fd);

#endif
