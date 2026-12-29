# musl's own for this processor: the thread pointer is an ordinary register that a program sets by
# itself (DDR-1260 P6). The kernel keeps it like every other register.
	.text
	.global __set_thread_area
	.type __set_thread_area, @function
__set_thread_area:
	mv tp, a0
	li a0, 0
	ret
