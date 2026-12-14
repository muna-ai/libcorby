# dlmalloc

Unmodified upstream dlmalloc 2.8.6, downloaded December 9, 2026 from
https://gee.cs.oswego.edu/pub/misc/malloc.c .

SHA256: `be7be56b40b4b31417e74e77687f9b96127ea6cae534cf236aee40a4c739508d`

Doug Lea released this source into the public domain under CC0; its original
notice is retained in `malloc.c` and `LICENSE`.

Corby's `memory/arena.c` includes this file privately with only mspace entry
points, OS growth disabled, and pool-external synchronization. All dlmalloc
symbols have internal linkage. Detected corruption jumps only across C allocator
frames to poison the arena and return an error; no process abort is introduced.
