/* kernel/include/errno.h — POSIX errno values (Phase 5b, ADR-022).
 *
 * NSI-v2 convention: a syscall handler (and the uaccess primitives) return the
 * NEGATED value on failure — e.g. `return -EFAULT;`. A success is >= 0. The musl
 * arch port (slice 5c) negates the returned value back into `errno`.
 */
#pragma once

#define EPERM           1   /* operation not permitted              */
#define ENOENT          2   /* no such file or directory            */
#define ESRCH           3   /* no such process                      */
#define EINTR           4   /* interrupted by a signal with a handler (DDR-1174) */
#define EIO             5   /* I/O error                            */
#define E2BIG           7   /* argument list too long (DDR-1032)    */
#define ENOEXEC         8   /* exec format error (bad/oversized ELF) */
#define EBADF           9   /* bad file descriptor                  */
#define ECHILD         10   /* no child processes                   */
#define EAGAIN         11   /* try again (WNOHANG, no child ready)   */
#define ENOMEM         12   /* out of memory                        */
#define EACCES         13   /* permission denied                    */
#define EFAULT         14   /* bad address (user pointer)           */
#define EROFS          30   /* read-only file system (DDR-1213 P5.1)  */
#define EMLINK         31   /* too many links (DDR-1213 P5.1)         */
#define EXDEV          18   /* cross-mount rename or link (DDR-1213 P4.1) */
#define ENOTDIR        20   /* a path component is not a directory (DDR-1213 P3.1) */
#define EISDIR         21   /* is a directory (DDR-1213 P3.1)       */
#define EINVAL         22   /* invalid argument                     */
#define EEXIST         17   /* file/entry already exists            */
#define EBUSY          16   /* resource busy (DDR-1181: exec with live threads) */
#define EIDRM          43   /* identifier removed (DDR-1178 A2.2: shmat after IPC_RMID) */
#define EMFILE         24   /* too many open files                  */
#define EPIPE          32   /* broken pipe: write with no reader (DDR-787) */
#define ESPIPE         29   /* illegal seek (non-seekable fd)       */
#define ERANGE         34   /* result too large for the buffer      */
#define EDEADLK        35   /* resource deadlock (DDR-1216 P1)      */
#define ENAMETOOLONG   36   /* file name / string too long          */
#define ENODEV         19   /* no such device (e.g. no GPU framebuffer) */
#define ENOLCK         37   /* no locks available (DDR-1216 P1)     */
#define ENOSYS         38   /* function not implemented             */
#define ENOTEMPTY      39   /* directory not empty (DDR-1218 A10)   */
#define ENOSPC         28   /* no space left (bounded kernel table full) */
#define EFBIG          27   /* file too large (DDR-1089: SFS 4-extent ceiling) */
#define ETAMPER       133  /* DDR-812: record hash failed verification */
#define ENOKEY        126  /* DDR-834: key derivation failed (Linux value) */
#define ETIMEDOUT     110  /* DDR-955: timed-block wait expired */
#define EILSEQ         84   /* not a valid byte code (DDR-1244)     */
#define ELOOP          40  /* DDR-1034: bounded executor hit its step cap  */
#define EOVERFLOW      75  /* DDR-1034: operand stack would overflow       */
