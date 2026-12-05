#include "my_vm.h"
#include <string.h>
#include <sys/mman.h>

/* Memory used by the virtual memory manager. */
void *physical_mem = NULL;
pde_t *page_directory = NULL;
unsigned char *physical_bitmap = NULL;
unsigned char *virtual_bitmap = NULL;

unsigned long long num_phys_pages = 0;
unsigned long long num_virt_pages = 0;
int offset_bits = 0;
int outer_bits = 0;
int inner_bits = 0;

struct tlb tlb_store;
static unsigned long long tlb_lookups = 0;
static unsigned long long tlb_misses = 0;
static pthread_mutex_t vm_lock = PTHREAD_MUTEX_INITIALIZER;

/* Helper functions for page bitmaps, page tables, and the TLB. */
static int bit_get(unsigned char *bitmap, unsigned long long page) {
    return (bitmap[page / 8] >> (page % 8)) & 1;
}

static void bit_set(unsigned char *bitmap, unsigned long long page, int used) {
    unsigned char mask = (unsigned char)(1U << (page % 8));
    if (used)
        bitmap[page / 8] |= mask;
    else
        bitmap[page / 8] &= (unsigned char)~mask;
}

static uint32_t vpn_of(void *va) {
    return (uint32_t)((uintptr_t)va >> offset_bits);
}

static uint32_t offset_of(void *va) {
    return (uint32_t)((uintptr_t)va & (PGSIZE - 1));
}

static unsigned int outer_index(uint32_t vpn) {
    return vpn >> inner_bits;
}

static unsigned int inner_index(uint32_t vpn) {
    return vpn & ((1U << inner_bits) - 1);
}

static void *frame_address(unsigned int frame) {
    return (unsigned char *)physical_mem + (size_t)frame * PGSIZE;
}

static int frame_number(void *pa) {
    uintptr_t base = (uintptr_t)physical_mem;
    uintptr_t addr = (uintptr_t)pa;
    if (addr < base || addr - base >= (uintptr_t)MEMSIZE || // for the last variable, why are we type casting it to the type it already is?
        (addr - base) % PGSIZE != 0)
        return -1;
    return (int)((addr - base) / PGSIZE);
}

static int free_frame(void) {
    unsigned long long i;
    for (i = 1; i < num_phys_pages; i++) {
        if (!bit_get(physical_bitmap, i)) {
            bit_set(physical_bitmap, i, 1);
            return (int)i;
        }
    }
    return -1;
}

static void init_memory(void) {
    if (physical_mem)
        return;

    if (PGSIZE < 4096 || (PGSIZE & (PGSIZE - 1)) != 0 ||
        TLB_ENTRIES <= 0 || MEMSIZE % PGSIZE != 0) {
        fprintf(stderr, "Invalid page size, memory size, or TLB size\n");
        exit(1);
    }

    offset_bits = __builtin_ctz(PGSIZE);
    outer_bits = (32 - offset_bits) / 2;
    inner_bits = (32 - offset_bits) - outer_bits;
    if (outer_bits <= 0 || inner_bits <= 0 ||
        ((size_t)1 << outer_bits) * sizeof(pde_t) > PGSIZE ||
        ((size_t)1 << inner_bits) * sizeof(pte_t) > PGSIZE) {
        fprintf(stderr, "Page size cannot hold the two-level page tables\n");
        exit(1);
    }

    /* mmap reserves the simulated RAM without touching all 1 GB at startup. */
    physical_mem = mmap(NULL, MEMSIZE, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (physical_mem == MAP_FAILED) {
        perror("Physical memory allocation failed");
        exit(1);
    }

    num_phys_pages = (unsigned long long)MEMSIZE / PGSIZE;
    num_virt_pages = MAX_MEMSIZE / PGSIZE;
    physical_bitmap = calloc((size_t)((num_phys_pages + 7) / 8), 1);
    virtual_bitmap = calloc((size_t)((num_virt_pages + 7) / 8), 1);
    if (!physical_bitmap || !virtual_bitmap) {
        perror("Bitmap allocation failed");
        exit(1);
    }

    /* Frame zero holds the root page directory. VPN zero is reserved as NULL. */
    page_directory = (pde_t *)physical_mem;
    bit_set(physical_bitmap, 0, 1);
    bit_set(virtual_bitmap, 0, 1);
    memset(&tlb_store, 0, sizeof(tlb_store));
}

static int add_tlb_locked(void *va, void *pa) {
    int frame = frame_number(pa);
    if (frame < 0)
        return -1;
    uint32_t vpn = vpn_of(va);
    unsigned int index = vpn % TLB_ENTRIES;
    tlb_store.entries[index].vpn = vpn;
    tlb_store.entries[index].pfn = (uint32_t)frame;
    tlb_store.entries[index].valid = true;
    return 0;
}

static pte_t *check_tlb_locked(void *va) {
    uint32_t vpn = vpn_of(va);
    struct tlb_entry *entry = &tlb_store.entries[vpn % TLB_ENTRIES];
    tlb_lookups++;
    if (entry->valid && entry->vpn == vpn)
        return (pte_t *)((unsigned char *)frame_address(entry->pfn) + offset_of(va));
    tlb_misses++;
    return NULL;
}

static pte_t *translate_locked(pde_t *pgdir, void *va) {
    if (!pgdir || (uintptr_t)va >= MAX_MEMSIZE)
        return NULL;

    pte_t *cached = check_tlb_locked(va);
    if (cached)
        return cached;

    uint32_t vpn = vpn_of(va);
    pde_t pde = pgdir[outer_index(vpn)];
    if (!pde)
        return NULL;

    pte_t *table = (pte_t *)frame_address(pde - 1);
    pte_t pte = table[inner_index(vpn)];
    if (!pte)
        return NULL;

    void *page = frame_address(pte - 1);
    add_tlb_locked(va, page);
    return (pte_t *)((unsigned char *)page + offset_of(va));
}

static int page_map_locked(pde_t *pgdir, void *va, void *pa) {
    if (!pgdir || (uintptr_t)va >= MAX_MEMSIZE || offset_of(va) ||
        frame_number(pa) < 0)
        return -1;

    uint32_t vpn = vpn_of(va);
    unsigned int outer = outer_index(vpn);
    unsigned int inner = inner_index(vpn);
    if (pgdir[outer] == 0) {
        int frame = free_frame();
        if (frame < 0)
            return -1;
        memset(frame_address(frame), 0, PGSIZE);
        pgdir[outer] = (pde_t)(frame + 1);
    }

    pte_t *table = (pte_t *)frame_address(pgdir[outer] - 1);
    if (table[inner] != 0)
        return -1;

    int frame = frame_number(pa);
    bit_set(physical_bitmap, (unsigned int)frame, 1);
    table[inner] = (pte_t)(frame + 1);
    bit_set(virtual_bitmap, vpn, 1);
    add_tlb_locked(va, pa);
    return 0;
}

static void *get_next_avail_locked(int num_pages) {
    if (num_pages <= 0 || (unsigned long long)num_pages >= num_virt_pages)
        return NULL;

    unsigned long long start = 1, run = 0, i;
    for (i = 1; i < num_virt_pages; i++) {
        if (!bit_get(virtual_bitmap, i)) {
            if (run == 0)
                start = i;
            run++;
            if (run == (unsigned int)num_pages)
                return (void *)(uintptr_t)(start * PGSIZE);
        } else {
            run = 0;
        }
    }
    return NULL;
}

static void unmap_locked(uint32_t vpn) {
    unsigned int outer = outer_index(vpn);
    pde_t pde = page_directory[outer];
    if (!pde)
        return;
    pte_t *table = (pte_t *)frame_address(pde - 1);
    pte_t pte = table[inner_index(vpn)];
    if (!pte)
        return;

    bit_set(physical_bitmap, pte - 1, 0);
    bit_set(virtual_bitmap, vpn, 0);
    table[inner_index(vpn)] = 0;
    struct tlb_entry *entry = &tlb_store.entries[vpn % TLB_ENTRIES];
    if (entry->valid && entry->vpn == vpn)
        entry->valid = false;

    unsigned int i;
    for (i = 0; i < (1U << inner_bits); i++) {
        if (table[i])
            return;
    }
    bit_set(physical_bitmap, pde - 1, 0);
    page_directory[outer] = 0;
}

static int valid_range_locked(void *va, int size) {
    unsigned long long begin = (uintptr_t)va;
    unsigned long long end = begin + (unsigned long long)size;
    if (size <= 0 || begin < PGSIZE || begin >= MAX_MEMSIZE || end > MAX_MEMSIZE)
        return 0;
    unsigned long long first = begin / PGSIZE;
    unsigned long long last = (end - 1) / PGSIZE;
    unsigned long long i;
    for (i = first; i <= last; i++) {
        if (!bit_get(virtual_bitmap, i))
            return 0;
    }
    return 1;
}

/*
Function responsible for allocating and setting your physical memory 
*/
void set_physical_mem() {

    //Allocate physical memory using mmap or malloc; this is the total size of
    //your memory you are simulating
    //HINT: Also calculate the number of physical and virtual pages and allocate
    //virtual and physical bitmaps and initialize them
    pthread_mutex_lock(&vm_lock);
    init_memory();
    pthread_mutex_unlock(&vm_lock);
}

/*
 * Part 2: Add a virtual to physical page translation to the TLB.
 * Feel free to extend the function arguments or return type.
 */
int
add_TLB(void *va, void *pa)
{

    /*Part 2 HINT: Add a virtual to physical page translation to the TLB */
    pthread_mutex_lock(&vm_lock);
    init_memory();
    int result = add_tlb_locked(va, pa);
    pthread_mutex_unlock(&vm_lock);
    return result;
}

/*
 * Part 2: Check TLB for a valid translation.
 * Returns the physical page address.
 * Feel free to extend this function and change the return type.
 */
pte_t *
check_TLB(void *va) {

    /* Part 2: TLB lookup code here */
    pthread_mutex_lock(&vm_lock);
    init_memory();
    pte_t *result = check_tlb_locked(va);
    pthread_mutex_unlock(&vm_lock);
    return result;
}

/* Keep the two helper names declared in the original header. */
bool check_in_tlb(void *va) {
    return check_TLB(va) != NULL;
}

void put_in_tlb(void *va, void *pa) {
    add_TLB(va, pa);
}

/*
 * Part 2: Print TLB miss rate.
 * Feel free to extend the function arguments or return type.
 */
void
print_TLB_missrate()
{

    /*Part 2 Code here to calculate and print the TLB miss rate*/
    pthread_mutex_lock(&vm_lock);
    double miss_rate = tlb_lookups ? (double)tlb_misses / tlb_lookups : 0.0;
    fprintf(stderr, "TLB miss rate %lf\n", miss_rate);
    pthread_mutex_unlock(&vm_lock);
}

/*
The function takes a virtual address and page directories starting address and
performs translation to return the physical address
*/
pte_t *translate(pde_t *pgdir, void *va) {
    /* Part 1 HINT: Get the Page directory index (1st level) Then get the
    * 2nd-level-page table index using the virtual address.  Using the page
    * directory index and page table index get the physical address.
    */
    
    
    
    /* Part 2 HINT: Check the TLB before performing the translation. If
    * translation exists, then you can return physical address from the TLB.
    */
    

    //If translation not successful, then return NULL
    pthread_mutex_lock(&vm_lock);
    init_memory();
    pte_t *result = translate_locked(pgdir, va);
    pthread_mutex_unlock(&vm_lock);
    return result;
}

/*
The function takes a page directory address, virtual address, physical address
as an argument, and sets a page table entry. This function will walk the page
directory to see if there is an existing mapping for a virtual address. If the
virtual address is not present, then a new entry will be added
*/
int
page_map(pde_t *pgdir, void *va, void *pa)
{

    /*HINT: Similar to translate(), find the page directory (1st level)
        and page table (2nd-level) indices. If no mapping exists, set the
        virtual to physical mapping */
    pthread_mutex_lock(&vm_lock);
    init_memory();
    int result = page_map_locked(pgdir, va, pa);
    pthread_mutex_unlock(&vm_lock);
    return result;
}

/*Function that gets the next available page
*/
void *get_next_avail(int num_pages) {

    //Use virtual address bitmap to find the next free page
    pthread_mutex_lock(&vm_lock);
    init_memory();
    void *result = get_next_avail_locked(num_pages);
    pthread_mutex_unlock(&vm_lock);
    return result;
}

/* Function responsible for allocating pages
and used by the benchmark
*/
void *t_malloc(unsigned int num_bytes) {

    /* 
     * HINT: If the physical memory is not yet initialized, then allocate and initialize.
     */

   /* 
    * HINT: If the page directory is not initialized, then initialize the
    * page directory. Next, using get_next_avail(), check if there are free pages. If
    * free pages are available, set the bitmaps and map a new page. Note, you will 
    * have to mark which physical pages are used. 
    */
    if (num_bytes == 0)
        return NULL;
    pthread_mutex_lock(&vm_lock);
    init_memory();

    unsigned long long pages = ((unsigned long long)num_bytes + PGSIZE - 1) / PGSIZE;
    if (pages >= num_phys_pages) {
        pthread_mutex_unlock(&vm_lock);
        return NULL;
    }

    void *start = get_next_avail_locked((int)pages);
    if (!start) {
        pthread_mutex_unlock(&vm_lock);
        return NULL;
    }

    unsigned long long i;
    for (i = 0; i < pages; i++) {
        int frame = free_frame();
        if (frame < 0)
            break;
        void *va = (void *)((uintptr_t)start + (uintptr_t)i * PGSIZE);
        if (page_map_locked(page_directory, va, frame_address(frame)) != 0) {
            bit_set(physical_bitmap, (unsigned int)frame, 0);
            break;
        }
    }

    if (i != pages) {
        while (i > 0) {
            i--;
            unmap_locked(vpn_of((void *)((uintptr_t)start + (uintptr_t)i * PGSIZE)));
        }
        start = NULL;
    }
    pthread_mutex_unlock(&vm_lock);
    return start;
}

/* Responsible for releasing one or more memory pages using virtual address (va)
*/
void t_free(void *va, int size) {

    /* Part 1: Free the page table entries starting from this virtual address
     * (va). Also mark the pages free in the bitmap. Perform free only if the 
     * memory from "va" to va+size is valid.
     *
     * Part 2: Also, remove the translation from the TLB
     */
    pthread_mutex_lock(&vm_lock);
    init_memory();
    if (!valid_range_locked(va, size)) {
        fprintf(stderr, "t_free: invalid virtual address range\n");
        pthread_mutex_unlock(&vm_lock);
        return;
    }

    unsigned long long first = (uintptr_t)va / PGSIZE;
    unsigned long long last = ((uintptr_t)va + (unsigned long long)size - 1) / PGSIZE;
    unsigned long long i;
    for (i = first; i <= last; i++)
        unmap_locked((uint32_t)i);
    pthread_mutex_unlock(&vm_lock);
}

/* The function copies data pointed by "val" to physical
 * memory pages using virtual address (va)
 * The function returns 0 if the put is successfull and -1 otherwise.
*/
int put_value(void *va, void *val, int size) {

    /* HINT: Using the virtual address and translate(), find the physical page. Copy
     * the contents of "val" to a physical page. NOTE: The "size" value can be larger 
     * than one page. Therefore, you may have to find multiple pages using translate()
     * function.
     */
    pthread_mutex_lock(&vm_lock);
    init_memory();
    if (!val || !valid_range_locked(va, size)) {
        fprintf(stderr, "put_value: invalid virtual address range\n");
        pthread_mutex_unlock(&vm_lock);
        exit(EXIT_FAILURE);
    }

    uintptr_t addr = (uintptr_t)va;
    int copied = 0;
    while (copied < size) {
        int chunk = PGSIZE - (int)(addr % PGSIZE);
        if (chunk > size - copied)
            chunk = size - copied;
        pte_t *pa = translate_locked(page_directory, (void *)addr);
        if (!pa) {
            fprintf(stderr, "put_value: unmapped address\n");
            pthread_mutex_unlock(&vm_lock);
            exit(EXIT_FAILURE);
        }
        memcpy(pa, (unsigned char *)val + copied, (size_t)chunk);
        addr += chunk;
        copied += chunk;
    }
    pthread_mutex_unlock(&vm_lock);
    return 0;
}

/*Given a virtual address, this function copies the contents of the page to val*/
void get_value(void *va, void *val, int size) {

    /* HINT: put the values pointed to by "va" inside the physical memory at given
        * "val" address. Assume you can access "val" directly by derefencing them.
        */
    pthread_mutex_lock(&vm_lock);
    init_memory();
    if (!val || !valid_range_locked(va, size)) {
        fprintf(stderr, "get_value: invalid virtual address range\n");
        pthread_mutex_unlock(&vm_lock);
        exit(EXIT_FAILURE);
    }

    uintptr_t addr = (uintptr_t)va;
    int copied = 0;
    while (copied < size) {
        int chunk = PGSIZE - (int)(addr % PGSIZE);
        if (chunk > size - copied)
            chunk = size - copied;
        pte_t *pa = translate_locked(page_directory, (void *)addr);
        if (!pa) {
            fprintf(stderr, "get_value: unmapped address\n");
            pthread_mutex_unlock(&vm_lock);
            exit(EXIT_FAILURE);
        }
        memcpy((unsigned char *)val + copied, pa, (size_t)chunk);
        addr += chunk;
        copied += chunk;
    }
    pthread_mutex_unlock(&vm_lock);
}

/*
This function receives two matrices mat1 and mat2 as an argument with size
argument representing the number of rows and columns. After performing matrix
multiplication, copy the result to answer.
*/
void mat_mult(void *mat1, void *mat2, int size, void *answer) {

    /* Hint: You will index as [i * size + j] where  "i, j" are the indices of the
         * matrix accessed. Similar to the code in test.c, you will use get_value() to
         * load each element and perform multiplication. Take a look at test.c! In addition to 
         * getting the values from two matrices, you will perform multiplication and 
         * store the result to the "answer array"
         */
    int i, j, k;
    for (i = 0; i < size; i++) {
        for (j = 0; j < size; j++) {
            unsigned int a, b, c = 0;
            for (k = 0; k < size; k++) {
                uintptr_t address_a = (uintptr_t)mat1 +
                    ((i * size + k) * sizeof(int));
                uintptr_t address_b = (uintptr_t)mat2 +
                    ((k * size + j) * sizeof(int));
                get_value((void *)address_a, &a, sizeof(int));
                get_value((void *)address_b, &b, sizeof(int));
                c += a * b;
            }
            uintptr_t address_c = (uintptr_t)answer +
                ((i * size + j) * sizeof(int));
            put_value((void *)address_c, &c, sizeof(int));
        }
    }
}

