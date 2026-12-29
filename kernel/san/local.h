/* kernel/san/local.h — included first in the checking kernel's lwIP (DDR-1262): every symbol is in
 * this kernel, so an address is found relative to the code and needs no entry in the KASLR table. */
#pragma GCC visibility push(hidden)
