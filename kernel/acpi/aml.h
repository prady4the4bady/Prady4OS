/* kernel/acpi/aml.h -- DDR-1244: an interpreter for the firmware's AML. Used by
 * one thread only (acpi_os.c), or by the host test (tools/ci/amltest.c). */
#pragma once
#include <stdint.h>

enum { AML_NONE, AML_INT, AML_STR, AML_BUF, AML_PKG, AML_FIELD, AML_DEVICE, AML_EVENT, AML_METHOD,
       AML_MUTEX, AML_REGION, AML_POWER, AML_CPU, AML_THERMAL, AML_BFIELD,     /* ObjectType's */
       AML_REF, AML_BOX, AML_PATH, AML_SCOPE };

struct aml_node;

struct aml_obj {
    uint8_t  type, a, b, c;
    uint32_t refs;
    union {
        uint64_t i;
        struct { uint8_t *p; uint32_t len; } s;             /* STR (and a 0), BUF */
        struct { struct aml_obj **v; uint32_t n; } pkg;
        struct {                                            /* a: AccessType, b: flags */
            struct aml_node *at, *bank;                     /* c = 1: at is the index, bank the data */
            uint32_t bit, bits;
            uint64_t bankval;
        } f;
        struct {                                            /* a: space, b: 1 when base and len are known */
            uint64_t base, len;
            const uint8_t *p, *end;
        } r;
        struct { const uint8_t *p, *end; } m;               /* a: arguments; p = 0: _OSI */
        struct { struct aml_obj *o; struct aml_node *n; uint32_t idx, bits; } ref;  /* a: R_* */
    };
    const uint8_t  *path;                                   /* AML_PATH: a name, looked up when used */
    struct aml_obj *next;                                   /* on its way out */
};

struct aml_node {
    char             name[4];
    uint32_t         refs;
    struct aml_node *up, *next, *child, *alias, *temp;
    struct aml_obj  *obj;
};

int  aml_init(void);
int  aml_load(const uint8_t *code, uint32_t len, int bits64);  /* 0, or the first error */
struct aml_node *aml_child(struct aml_node *n, const char *name);
struct aml_node *aml_next(struct aml_node *n);                 /* 0: the root; all nodes in turn */
int  aml_call(struct aml_node *n, const uint64_t *arg, int args, struct aml_obj **out);
int  aml_int(struct aml_obj *o, uint64_t *v);
struct aml_obj *aml_at(struct aml_obj *pkg, uint32_t i);       /* 0, or to be dropped */
void aml_drop(struct aml_obj *o);
int  aml_is(struct aml_node *dev, const char *id);             /* _HID or _CID */

extern uint32_t aml_nodes, aml_errors;

/* From the system. All return 0 or -errno. */
void    *aml_os_alloc(uint32_t n);                             /* zeroed */
void     aml_os_free(void *p);
int      aml_os_mem(uint64_t at, unsigned bytes, uint64_t *v, int write);
int      aml_os_io(uint64_t at, unsigned bytes, uint64_t *v, int write);
int      aml_os_pci(unsigned bus, unsigned dev, unsigned fn, uint64_t at, unsigned bytes, uint64_t *v, int write);
int      aml_os_ec(uint64_t at, uint64_t *v, int write);
int      aml_os_lock(int take);                                /* the global lock */
void     aml_os_sleep(uint64_t ms);
void     aml_os_stall(uint64_t us);
uint64_t aml_os_ns(void);
uint32_t aml_os_stack(void);                                   /* bytes left */
void     aml_os_say(const char *what, const struct aml_node *at, int err);
