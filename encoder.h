#ifndef LEAST_QP
#define LEAST_QP 22
#endif
enum { FULL_BYTES = 480000, FULL_QP = 36 };     // size of a full frame, and the first guess for it
// Our version of a Vulkan function, or the real one if there is nothing to change.
void *encoder_function(const char *name, void *real, void (*log)(const char *, ...));
