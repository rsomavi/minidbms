CC     = gcc
CFLAGS = -Wall -Wextra -O2
ENGINE = ../storage-engine
SRCS   = $(addprefix $(ENGINE)/, buffer_manager.c buffer_frame.c page_table.c \
         eviction_policy.c trace.c disk.c page.c heap.c schema.c btree.c index_manager.c)

index_buffer: index_buffer.c $(SRCS)
	$(CC) $(CFLAGS) -o $@ $^

clean:
	rm -f index_buffer
