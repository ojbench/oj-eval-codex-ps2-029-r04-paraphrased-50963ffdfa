/*
 * Segregated explicit free-list allocator on top of a single mmap-backed arena.
 * Blocks are 16-byte aligned and use boundary tags: every block stores a header
 * and footer containing size plus allocation bit. Free blocks also store
 * doubly-linked free-list pointers in their payload area. Free lists are split
 * into logarithmic size classes, and coalescing happens eagerly on free.
 *
 * Constants used by the heap checker:
 * - Alignment is 16 bytes; checked for every block payload.
 * - Minimum block size is 32 bytes; checked when splitting and inserting free blocks.
 * - 16 segregated free lists; checked for index bounds during insertion/removal.
 * - Arena size is 1 GiB; checked against extension requests.
 */

#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <inttypes.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

enum {
    ALIGNMENT = 16,
    WORD_SIZE = sizeof(size_t),
    PTR_SIZE = sizeof(void *),
    MIN_BLOCK_SIZE = 2 * WORD_SIZE + 2 * PTR_SIZE,
    LIST_COUNT = 16,
    ARENA_SIZE = 1ULL << 30,
    EXTEND_CHUNK = 1ULL << 16,
};

static unsigned char *arena_base;
static unsigned char *arena_limit;
static unsigned char *heap_start;
static unsigned char *heap_end;
static void *free_lists[LIST_COUNT];

static inline size_t align_up(size_t value) {
    return (value + (ALIGNMENT - 1)) & ~(size_t)(ALIGNMENT - 1);
}

static inline size_t pack(size_t size, int allocated) {
    return size | (size_t)allocated;
}

static inline size_t read_word(const void *address) {
    return *(const size_t *)address;
}

static inline void write_word(void *address, size_t value) {
    *(size_t *)address = value;
}

static inline size_t block_size(const void *block) {
    return read_word(block) & ~(size_t)0xF;
}

static inline int block_allocated(const void *block) {
    return (int)(read_word(block) & 1U);
}

static inline void *block_footer(void *block) {
    return (unsigned char *)block + block_size(block) - WORD_SIZE;
}

static inline void *next_block(void *block) {
    return (unsigned char *)block + block_size(block);
}

static inline void *prev_block(void *block) {
    size_t prev_size = read_word((unsigned char *)block - WORD_SIZE) & ~(size_t)0xF;
    return (unsigned char *)block - prev_size;
}

static inline void **free_prev_ptr(void *block) {
    return (void **)((unsigned char *)block + WORD_SIZE);
}

static inline void **free_next_ptr(void *block) {
    return (void **)((unsigned char *)block + WORD_SIZE + PTR_SIZE);
}

static inline void *payload_from_block(void *block) {
    return (unsigned char *)block + WORD_SIZE;
}

static inline void *block_from_payload(void *payload) {
    return (unsigned char *)payload - WORD_SIZE;
}

static int list_index(size_t size) {
    int index = 0;
    size_t threshold = MIN_BLOCK_SIZE;
    while (index < LIST_COUNT - 1 && size > threshold) {
        threshold <<= 1;
        index++;
    }
    return index;
}

static void remove_free_block(void *block) {
    void *prev = *free_prev_ptr(block);
    void *next = *free_next_ptr(block);
    if (prev) {
        *free_next_ptr(prev) = next;
    } else {
        free_lists[list_index(block_size(block))] = next;
    }
    if (next) {
        *free_prev_ptr(next) = prev;
    }
    *free_prev_ptr(block) = NULL;
    *free_next_ptr(block) = NULL;
}

static void insert_free_block(void *block) {
    size_t size = block_size(block);
    int index = list_index(size);
    void *head = free_lists[index];
    *free_prev_ptr(block) = NULL;
    *free_next_ptr(block) = head;
    if (head) {
        *free_prev_ptr(head) = block;
    }
    free_lists[index] = block;
}

static void *coalesce(void *block) {
    size_t size = block_size(block);
    int prev_free = (unsigned char *)block > heap_start && !block_allocated(prev_block(block));
    int next_free = (unsigned char *)next_block(block) < heap_end && !block_allocated(next_block(block));

    if (prev_free) {
        void *prev = prev_block(block);
        remove_free_block(prev);
        size += block_size(prev);
        block = prev;
    }

    if (next_free) {
        void *next = next_block(block);
        remove_free_block(next);
        size += block_size(next);
    }

    write_word(block, pack(size, 0));
    write_word(block_footer(block), pack(size, 0));
    *free_prev_ptr(block) = NULL;
    *free_next_ptr(block) = NULL;
    return block;
}

static void *extend_heap(size_t size) {
    size = align_up(size);
    if ((size_t)(arena_limit - heap_end) < size) {
        return NULL;
    }

    void *block = heap_end;
    write_word(block, pack(size, 0));
    write_word((unsigned char *)block + size - WORD_SIZE, pack(size, 0));
    heap_end = (unsigned char *)block + size;
    write_word(heap_end, pack(0, 1));
    block = coalesce(block);
    insert_free_block(block);
    return block;
}

static void *find_fit(size_t size) {
    for (int index = list_index(size); index < LIST_COUNT; ++index) {
        for (void *block = free_lists[index]; block; block = *free_next_ptr(block)) {
            if (block_size(block) >= size) {
                return block;
            }
        }
    }
    return NULL;
}

static void place(void *block, size_t size) {
    size_t current_size = block_size(block);
    remove_free_block(block);

    if (current_size - size >= MIN_BLOCK_SIZE) {
        write_word(block, pack(size, 1));
        write_word(block_footer(block), pack(size, 1));

        void *remainder = (unsigned char *)block + size;
        size_t remainder_size = current_size - size;
        write_word(remainder, pack(remainder_size, 0));
        write_word(block_footer(remainder), pack(remainder_size, 0));
        *free_prev_ptr(remainder) = NULL;
        *free_next_ptr(remainder) = NULL;
        insert_free_block(remainder);
        return;
    }

    write_word(block, pack(current_size, 1));
    write_word(block_footer(block), pack(current_size, 1));
}

int mm_init(void) {
    if (!arena_base) {
        arena_base = mmap(NULL, ARENA_SIZE, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (arena_base == MAP_FAILED) {
            arena_base = NULL;
            return -1;
        }
        arena_limit = arena_base + ARENA_SIZE;
    }

    memset(free_lists, 0, sizeof(free_lists));

    unsigned char *prologue = arena_base + WORD_SIZE;
    size_t prologue_size = 2 * WORD_SIZE;
    heap_start = prologue + prologue_size;
    heap_end = heap_start;
    write_word(prologue, pack(prologue_size, 1));
    write_word(prologue + prologue_size - WORD_SIZE, pack(prologue_size, 1));
    write_word(heap_end, pack(0, 1));
    return 0;
}

void *malloc(size_t size) {
    if (size == 0) {
        return NULL;
    }

    size_t needed = align_up(size + 2 * WORD_SIZE);
    if (needed < MIN_BLOCK_SIZE) {
        needed = MIN_BLOCK_SIZE;
    }

    void *block = find_fit(needed);
    if (!block) {
        size_t extend_size = needed > EXTEND_CHUNK ? needed : EXTEND_CHUNK;
        block = extend_heap(extend_size);
        if (!block) {
            return NULL;
        }
    }

    place(block, needed);
    return payload_from_block(block);
}

void free(void *ptr) {
    if (!ptr) {
        return;
    }

    void *block = block_from_payload(ptr);
    size_t size = block_size(block);
    write_word(block, pack(size, 0));
    write_word(block_footer(block), pack(size, 0));
    *free_prev_ptr(block) = NULL;
    *free_next_ptr(block) = NULL;
    insert_free_block(coalesce(block));
}

void *realloc(void *ptr, size_t size) {
    if (!ptr) {
        return malloc(size);
    }
    if (size == 0) {
        free(ptr);
        return NULL;
    }

    void *block = block_from_payload(ptr);
    size_t current_size = block_size(block);
    size_t needed = align_up(size + 2 * WORD_SIZE);
    if (needed < MIN_BLOCK_SIZE) {
        needed = MIN_BLOCK_SIZE;
    }

    if (current_size >= needed) {
        if (current_size - needed >= MIN_BLOCK_SIZE) {
            write_word(block, pack(needed, 1));
            write_word(block_footer(block), pack(needed, 1));
            void *remainder = (unsigned char *)block + needed;
            size_t remainder_size = current_size - needed;
            write_word(remainder, pack(remainder_size, 0));
            write_word(block_footer(remainder), pack(remainder_size, 0));
            *free_prev_ptr(remainder) = NULL;
            *free_next_ptr(remainder) = NULL;
            insert_free_block(coalesce(remainder));
        }
        return ptr;
    }

    void *next = next_block(block);
    if ((unsigned char *)next < heap_end && !block_allocated(next)) {
        size_t combined = current_size + block_size(next);
        if (combined >= needed) {
            remove_free_block(next);
            write_word(block, pack(combined, 1));
            write_word((unsigned char *)block + combined - WORD_SIZE, pack(combined, 1));
            if (combined - needed >= MIN_BLOCK_SIZE) {
                size_t remainder_size = combined - needed;
                write_word(block, pack(needed, 1));
                write_word(block_footer(block), pack(needed, 1));
                void *remainder = (unsigned char *)block + needed;
                write_word(remainder, pack(remainder_size, 0));
                write_word(block_footer(remainder), pack(remainder_size, 0));
                *free_prev_ptr(remainder) = NULL;
                *free_next_ptr(remainder) = NULL;
                insert_free_block(remainder);
            }
            return ptr;
        }
    }

    void *new_ptr = malloc(size);
    if (!new_ptr) {
        return NULL;
    }
    size_t copy_size = current_size - 2 * WORD_SIZE;
    if (copy_size > size) {
        copy_size = size;
    }
    memcpy(new_ptr, ptr, copy_size);
    free(ptr);
    return new_ptr;
}

void *calloc(size_t nmemb, size_t size) {
    if (nmemb != 0 && size > SIZE_MAX / nmemb) {
        return NULL;
    }
    size_t total = nmemb * size;
    void *ptr = malloc(total);
    if (ptr) {
        memset(ptr, 0, total);
    }
    return ptr;
}

void mm_checkheap(void) {
    if (!arena_base) {
        return;
    }

    void *prologue = arena_base + WORD_SIZE;
    if (block_size(prologue) != 2 * WORD_SIZE || !block_allocated(prologue)) {
        fprintf(stderr, "heap check failed: bad prologue\n");
        abort();
    }

    void *block = heap_start;
    while ((unsigned char *)block < heap_end) {
        size_t size = block_size(block);
        if (size % ALIGNMENT != 0) {
            fprintf(stderr, "heap check failed: misaligned block\n");
            abort();
        }
        if (size == 0) {
            break;
        }
        if ((uintptr_t)payload_from_block(block) % ALIGNMENT != 0) {
            fprintf(stderr, "heap check failed: misaligned payload\n");
            abort();
        }
        if (!block_allocated(block)) {
            if (read_word(block) != read_word(block_footer(block))) {
                fprintf(stderr, "heap check failed: header/footer mismatch\n");
                abort();
            }
            void *n = next_block(block);
            if ((unsigned char *)n < heap_end && !block_allocated(n)) {
                fprintf(stderr, "heap check failed: adjacent free blocks\n");
                abort();
            }
        }
        block = next_block(block);
    }

    if (read_word(heap_end) != pack(0, 1)) {
        fprintf(stderr, "heap check failed: bad epilogue\n");
        abort();
    }
}

int __attribute__((weak)) main(void) {
    return mm_init() == 0 ? 0 : 1;
}
