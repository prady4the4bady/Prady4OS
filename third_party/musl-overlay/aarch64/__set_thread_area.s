/* As ../__set_thread_area.s, for aarch64 (DDR-1260 P5): SYS_SET_TLS (27) so that the kernel knows the
 * thread pointer and refuses a wrong one. The pointer is already in x0. */
.text
.global __set_thread_area
.hidden __set_thread_area
.type __set_thread_area,%function
__set_thread_area:
	mov x8, #27
	svc 0
	ret
