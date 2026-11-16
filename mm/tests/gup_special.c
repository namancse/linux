// SPDX-License-Identifier: GPL-2.0-only
#include <kunit/test.h>
#include <linux/file.h>
#include <linux/kthread.h>
#include <linux/mm.h>
#include <linux/memremap.h>
#include <linux/ioport.h>
#include <linux/huge_mm.h>
#include <linux/pgtable.h>
#include <linux/sched/mm.h>
#include <linux/sizes.h>
#include <asm/e820/api.h>

#include "../vma.h"

static unsigned long test_start;
module_param(test_start, ulong, 0400);

#define TEST_SIZE SZ_32M
#define TEST_RESERVE_SIZE (PUD_SIZE + 2 * PMD_SIZE)

static const u8 special_owner;
static const u8 foreign_owner;

struct special_mapping {
	struct mm_struct *mm;
	struct page *backing;
	struct dev_pagemap pgmap;
	unsigned long pfn;
	unsigned long nr_pages;
	bool huge;
	bool pud;
	bool mapped;
	bool reserved;
	bool zero;
};

static vm_fault_t special_fault(struct vm_fault *vmf)
{
	struct special_mapping *mapping = vmf->vma->vm_private_data;

	if (vmf->pgoff >= mapping->nr_pages)
		return VM_FAULT_SIGBUS;
	return vmf_insert_mixed(vmf->vma, vmf->address,
				mapping->pfn + vmf->pgoff);
}

static vm_fault_t special_huge_fault(struct vm_fault *vmf, unsigned int order)
{
	struct special_mapping *mapping = vmf->vma->vm_private_data;
	unsigned long nr = 1UL << order;
	unsigned long offset = vmf->pgoff & ~(nr - 1);

	if (!vma_test(vmf->vma, VMA_SHARED_BIT))
		return VM_FAULT_FALLBACK;
	if (order == PUD_ORDER && !mapping->pud)
		return VM_FAULT_FALLBACK;
	if (!mapping->huge || (order != PMD_ORDER && order != PUD_ORDER) ||
	    offset + nr > mapping->nr_pages)
		return VM_FAULT_FALLBACK;
	if (mapping->zero) {
		struct folio *folio = mm_get_huge_zero_folio(vmf->vma->vm_mm);

		if (!folio)
			return VM_FAULT_OOM;
		return vmf_insert_folio_pmd(vmf, folio, false);
	}
	if (order == PUD_ORDER)
		return vmf_insert_pfn_pud(vmf, mapping->pfn + offset,
					  vmf->flags & FAULT_FLAG_WRITE);
	return vmf_insert_pfn_pmd(vmf, mapping->pfn + offset,
				 vmf->flags & FAULT_FLAG_WRITE);
}

static const struct vm_operations_struct special_vm_ops = {
	.gup_pfn_owner = &special_owner,
	.fault = special_fault,
	.huge_fault = special_huge_fault,
};

static const struct vm_operations_struct special_foreign_vm_ops = {
	.gup_pfn_owner = &foreign_owner,
	.fault = special_fault,
	.huge_fault = special_huge_fault,
};

static const struct vm_operations_struct special_unowned_vm_ops = {
	.fault = special_fault,
	.huge_fault = special_huge_fault,
};

static void special_mapping_free(void *data)
{
	struct special_mapping *mapping = data;

	if (mapping->mm)
		mmput(mapping->mm);
	if (mapping->mapped)
		memunmap_pages(&mapping->pgmap);
	if (mapping->reserved)
		release_mem_region(test_start - PMD_SIZE, TEST_RESERVE_SIZE);
}

static int special_publish(struct special_mapping *mapping)
{
	return dev_pagemap_enable_gup(&mapping->pgmap);
}

static struct special_mapping *special_mapping_alloc(struct kunit *test,
						     unsigned int order,
						     bool huge, bool split)
{
	struct special_mapping *mapping;
	struct vm_area_struct *vma;
	vm_flags_t flags = VM_READ | VM_WRITE | VM_MAYREAD | VM_MAYWRITE |
			   VM_SHARED | VM_MAYSHARE | VM_MIXEDMAP | VM_HUGEPAGE;
	int ret;

	mapping = kunit_kzalloc(test, sizeof(*mapping), GFP_KERNEL);
	if (!mapping)
		return NULL;
	ret = kunit_add_action_or_reset(test, special_mapping_free, mapping);
	if (ret)
		return NULL;
	if (!request_mem_region(test_start - PMD_SIZE, TEST_RESERVE_SIZE,
				"gup-special-test"))
		return NULL;
	mapping->reserved = true;
	mapping->nr_pages = 1UL << order;
	mapping->huge = huge;
	mapping->pud = split && order == PUD_ORDER;
	mapping->pfn = PHYS_PFN(test_start);
	mapping->pgmap.range.start = test_start;
	mapping->pgmap.range.end = test_start +
		max(TEST_SIZE, split ? PAGE_SIZE : PAGE_SIZE << order) - 1;
	mapping->pgmap.nr_range = 1;
	mapping->pgmap.type = MEMORY_DEVICE_GENERIC;
	mapping->pgmap.flags = PGMAP_FOLIO_LIFETIME;
	mapping->pgmap.owner = (void *)&special_owner;
	mapping->pgmap.vmemmap_shift = split ? 0 : order;
	if (IS_ERR(memremap_pages(&mapping->pgmap, NUMA_NO_NODE)))
		return NULL;
	mapping->mapped = true;
	mapping->backing = pfn_to_page(mapping->pfn);
	mapping->mm = mm_alloc();
	if (!mapping->mm)
		return NULL;
	vma = vm_area_alloc(mapping->mm);
	if (!vma)
		return NULL;
	vma->vm_start = PUD_SIZE;
	vma->vm_end = vma->vm_start + (mapping->nr_pages << PAGE_SHIFT);
	vma->vm_page_prot = vm_get_page_prot(flags);
	vma->vm_ops = &special_vm_ops;
	vma->vm_private_data = mapping;
	vm_flags_init(vma, flags);
	mmap_write_lock(mapping->mm);
	ret = insert_vm_struct(mapping->mm, vma);
	mmap_write_unlock(mapping->mm);
	if (ret) {
		vm_area_free(vma);
		return NULL;
	}
	return mapping;
}

static void special_gup_test(struct kunit *test, unsigned int order,
			     bool huge, bool split)
{
	struct special_mapping *mapping;
	struct page **pages;
	unsigned long nr, i, table_bytes;
	struct folio *folio;
	long got;
	int refs;
	pmd_t before, *pmd;
	pud_t *pud;
	p4d_t *p4d;
	pgd_t *pgd;

	mapping = special_mapping_alloc(test, order, huge, split);
	KUNIT_ASSERT_NOT_NULL(test, mapping);
	if (huge && !hugepage_global_enabled()) {
		kunit_skip(test, "THP policy disabled");
		return;
	}
	nr = min(mapping->nr_pages - 1, HPAGE_PMD_NR + 3);
	pages = kunit_kcalloc(test, nr, sizeof(*pages), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pages);
	folio = page_folio(mapping->backing);
	refs = folio_ref_count(folio);

	mmap_read_lock(mapping->mm);
	got = get_user_pages_remote(mapping->mm, PUD_SIZE + PAGE_SIZE, nr,
				    FOLL_WRITE, pages, NULL);
	mmap_read_unlock(mapping->mm);
	for (i = 0; i < max(got, 0L); i++)
		put_page(pages[i]);
	KUNIT_ASSERT_EQ(test, got, -EEXIST);
	KUNIT_EXPECT_EQ(test, folio_ref_count(folio), refs);
	pgd = pgd_offset(mapping->mm, PUD_SIZE);
	p4d = p4d_offset(pgd, PUD_SIZE);
	pud = pud_offset(p4d, PUD_SIZE);
	pmd = pmd_offset(pud, PUD_SIZE);
	before = *pmd;
	table_bytes = mm_pgtables_bytes(mapping->mm);
	if (huge) {
		KUNIT_EXPECT_TRUE(test, pmd_leaf(before));
		KUNIT_EXPECT_TRUE(test, pmd_special(before));
	}

	KUNIT_ASSERT_EQ(test, special_publish(mapping), 0);
	mmap_read_lock(mapping->mm);
	got = pin_user_pages_remote(mapping->mm, PUD_SIZE + PAGE_SIZE, nr,
				    FOLL_WRITE | FOLL_LONGTERM, pages, NULL);
	mmap_read_unlock(mapping->mm);
	KUNIT_EXPECT_EQ(test, got, nr);
	for (i = 0; i < max(got, 0L); i++) {
		KUNIT_EXPECT_PTR_EQ(test, pages[i], mapping->backing + i + 1);
		KUNIT_EXPECT_TRUE(test, folio_maybe_dma_pinned(page_folio(pages[i])));
	}
	if (got > 0)
		unpin_user_pages(pages, got);
	for (i = 0; i < mapping->nr_pages; i++)
		KUNIT_EXPECT_EQ(test, folio_ref_count(page_folio(mapping->backing + i)),
				refs);
	KUNIT_EXPECT_EQ(test, pmd_val(*pmd), pmd_val(before));
	KUNIT_EXPECT_EQ(test, mm_pgtables_bytes(mapping->mm), table_bytes);

	mmap_read_lock(mapping->mm);
	got = get_user_pages_remote(mapping->mm, PUD_SIZE + PAGE_SIZE, nr,
				    FOLL_WRITE, pages, NULL);
	mmap_read_unlock(mapping->mm);
	KUNIT_EXPECT_EQ(test, got, nr);
	for (i = 0; i < max(got, 0L); i++) {
		KUNIT_EXPECT_PTR_EQ(test, pages[i], mapping->backing + i + 1);
		put_page(pages[i]);
	}
	KUNIT_EXPECT_EQ(test, folio_ref_count(folio), refs);
	KUNIT_EXPECT_EQ(test, pmd_val(*pmd), pmd_val(before));
	KUNIT_EXPECT_EQ(test, mm_pgtables_bytes(mapping->mm), table_bytes);
}

static void special_pte(struct kunit *test)
{
	special_gup_test(test, PMD_ORDER, false, false);
}

static void special_pmd(struct kunit *test)
{
	special_gup_test(test, PMD_ORDER, true, false);
}

static void special_pmd_small_folios(struct kunit *test)
{
	special_gup_test(test, PMD_ORDER, true, true);
}

static void special_pmd_large_folio(struct kunit *test)
{
	special_gup_test(test, PMD_ORDER + 1, true, false);
}

static void special_pmd_gigabyte_folio(struct kunit *test)
{
	if (MAX_FOLIO_ORDER < PUD_ORDER) {
		kunit_skip(test, "configuration does not support PUD-order folios");
		return;
	}
	special_gup_test(test, PUD_ORDER, true, false);
}

static void special_pud(struct kunit *test)
{
	struct special_mapping *mapping;
	struct page **pages;
	unsigned long nr = HPAGE_PMD_NR + 3, i, table_bytes;
	pud_t *pud, before;
	p4d_t *p4d;
	long got;

	if (!IS_ALIGNED(test_start, PUD_SIZE)) {
		kunit_skip(test, "PUD test requires a PUD-aligned test range");
		return;
	}
	if (!hugepage_global_enabled()) {
		kunit_skip(test, "THP policy disabled");
		return;
	}
	mapping = special_mapping_alloc(test, PUD_ORDER, true, true);
	KUNIT_ASSERT_NOT_NULL(test, mapping);
	pages = kunit_kcalloc(test, nr, sizeof(*pages), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pages);
	mmap_read_lock(mapping->mm);
	got = get_user_pages_remote(mapping->mm, PUD_SIZE + PAGE_SIZE,
				    nr, FOLL_WRITE, pages, NULL);
	mmap_read_unlock(mapping->mm);
	for (i = 0; i < max(got, 0L); i++)
		put_page(pages[i]);
	KUNIT_ASSERT_EQ(test, got, -EEXIST);
	p4d = p4d_offset(pgd_offset(mapping->mm, PUD_SIZE), PUD_SIZE);
	pud = pud_offset(p4d, PUD_SIZE);
	before = *pud;
	KUNIT_ASSERT_TRUE(test, pud_leaf(before));
	KUNIT_EXPECT_TRUE(test, pud_special(before));
	table_bytes = mm_pgtables_bytes(mapping->mm);
	KUNIT_ASSERT_EQ(test, special_publish(mapping), 0);
	mmap_read_lock(mapping->mm);
	got = pin_user_pages_remote(mapping->mm, PUD_SIZE + PAGE_SIZE,
				    nr, FOLL_WRITE, pages, NULL);
	mmap_read_unlock(mapping->mm);
	KUNIT_EXPECT_EQ(test, got, nr);
	for (i = 0; i < max(got, 0L); i++)
		KUNIT_EXPECT_PTR_EQ(test, pages[i], mapping->backing + i + 1);
	if (got > 0)
		unpin_user_pages(pages, got);
	for (i = 0; i <= nr; i++)
		KUNIT_EXPECT_EQ(test, page_ref_count(mapping->backing + i), 1);
	KUNIT_EXPECT_EQ(test, pud_val(*pud), pud_val(before));
	KUNIT_EXPECT_EQ(test, mm_pgtables_bytes(mapping->mm), table_bytes);
}

struct registration_race {
	struct special_mapping *mapping;
	struct completion done;
	struct completion initialized;
	struct completion publish;
	int ret;
};

static int special_registration_thread(void *data)
{
	struct registration_race *race = data;
	struct special_mapping *mapping = race->mapping;
	void *addr;

	addr = memremap_pages(&mapping->pgmap, NUMA_NO_NODE);
	race->ret = PTR_ERR_OR_ZERO(addr);
	if (!race->ret) {
		mapping->mapped = true;
		complete(&race->initialized);
		wait_for_completion(&race->publish);
		race->ret = special_publish(mapping);
	} else {
		complete(&race->initialized);
	}
	complete(&race->done);
	while (!kthread_should_stop())
		schedule_timeout_uninterruptible(1);
	return 0;
}

static void special_registration_race(struct kunit *test)
{
	struct special_mapping *mapping;
	struct registration_race race;
	struct task_struct *thread;
	struct page *page;
	long got;
	unsigned int attempts = 0;

	mapping = special_mapping_alloc(test, PMD_ORDER, true, true);
	KUNIT_ASSERT_NOT_NULL(test, mapping);
	memunmap_pages(&mapping->pgmap);
	mapping->mapped = false;
	race.mapping = mapping;
	init_completion(&race.done);
	init_completion(&race.initialized);
	init_completion(&race.publish);
	thread = kthread_run(special_registration_thread, &race, "gup-register");
	KUNIT_ASSERT_FALSE(test, IS_ERR(thread));
	do {
		mmap_read_lock(mapping->mm);
		got = get_user_pages_remote(mapping->mm, PUD_SIZE, 1,
					    FOLL_WRITE, &page, NULL);
		mmap_read_unlock(mapping->mm);
		if (got == 1)
			put_page(page);
		else
			KUNIT_EXPECT_EQ(test, got, -EEXIST);
		attempts++;
		cond_resched();
	} while (!completion_done(&race.initialized));
	KUNIT_EXPECT_EQ(test, got, -EEXIST);
	complete(&race.publish);
	wait_for_completion(&race.done);
	kthread_stop(thread);
	KUNIT_EXPECT_EQ(test, race.ret, 0);
	kunit_info(test, "GUP attempts during registration: %u\n", attempts);
}

static void special_registration_rollback(struct kunit *test)
{
	struct special_mapping *mapping;
	struct page *page;
	long got;

	mapping = special_mapping_alloc(test, PMD_ORDER, true, false);
	KUNIT_ASSERT_NOT_NULL(test, mapping);
	mmap_read_lock(mapping->mm);
	got = get_user_pages_remote(mapping->mm, PUD_SIZE, 1,
				    FOLL_WRITE, &page, NULL);
	mmap_read_unlock(mapping->mm);
	if (got > 0)
		put_page(page);
	KUNIT_EXPECT_EQ(test, got, -EEXIST);
	memunmap_pages(&mapping->pgmap);
	mapping->mapped = false;
	mmap_read_lock(mapping->mm);
	got = get_user_pages_remote(mapping->mm, PUD_SIZE, 1,
				    FOLL_WRITE, &page, NULL);
	mmap_read_unlock(mapping->mm);
	if (got > 0)
		put_page(page);
	KUNIT_EXPECT_EQ(test, got, -EEXIST);
}

struct retirement {
	struct special_mapping *mapping;
	struct completion started;
	struct completion done;
};

static int special_retire_thread(void *data)
{
	struct retirement *retire = data;

	complete(&retire->started);
	memunmap_pages(&retire->mapping->pgmap);
	complete(&retire->done);
	while (!kthread_should_stop())
		schedule_timeout_uninterruptible(1);
	return 0;
}

static void special_retirement_test(struct kunit *test, bool pin)
{
	struct special_mapping *mapping;
	struct retirement retire;
	struct task_struct *thread;
	struct page *page, *rejected;
	unsigned long deadline;
	long got;

	mapping = special_mapping_alloc(test, PMD_ORDER, true, false);
	KUNIT_ASSERT_NOT_NULL(test, mapping);
	KUNIT_ASSERT_EQ(test, special_publish(mapping), 0);
	mmap_read_lock(mapping->mm);
	if (pin)
		got = pin_user_pages_remote(mapping->mm, PUD_SIZE, 1,
					    FOLL_WRITE, &page, NULL);
	else
		got = get_user_pages_remote(mapping->mm, PUD_SIZE, 1,
					    FOLL_WRITE, &page, NULL);
	mmap_read_unlock(mapping->mm);
	KUNIT_ASSERT_EQ(test, got, 1);
	retire.mapping = mapping;
	init_completion(&retire.started);
	init_completion(&retire.done);
	thread = kthread_run(special_retire_thread, &retire, "gup-retire");
	if (IS_ERR(thread)) {
		if (pin)
			unpin_user_page(page);
		else
			put_page(page);
		KUNIT_FAIL(test, "cannot start retirement thread");
		return;
	}
	wait_for_completion(&retire.started);
	deadline = jiffies + HZ;
	while (READ_ONCE(mapping->pgmap.gup_state) != PGMAP_GUP_DYING &&
	       time_before(jiffies, deadline))
		cond_resched();
	KUNIT_EXPECT_EQ(test, READ_ONCE(mapping->pgmap.gup_state), PGMAP_GUP_DYING);
	KUNIT_EXPECT_FALSE(test, completion_done(&retire.done));
	mmap_read_lock(mapping->mm);
	got = get_user_pages_remote(mapping->mm, PUD_SIZE, 1,
				    FOLL_WRITE, &rejected, NULL);
	mmap_read_unlock(mapping->mm);
	if (got > 0)
		put_page(rejected);
	KUNIT_EXPECT_EQ(test, got, -EEXIST);
	mmput(mapping->mm);
	mapping->mm = NULL;
	/* The original pin/reference must still protect usable metadata. */
	KUNIT_EXPECT_EQ(test, page_to_pfn(page), mapping->pfn);
	if (pin)
		unpin_user_page(page);
	else
		put_page(page);
	wait_for_completion(&retire.done);
	kthread_stop(thread);
	mapping->mapped = false;
}

static void special_pin_retirement(struct kunit *test)
{
	special_retirement_test(test, true);
}

static void special_get_retirement(struct kunit *test)
{
	special_retirement_test(test, false);
}

static void special_reuse_unpublished(struct kunit *test)
{
	struct special_mapping *mapping;
	struct page *page;
	void *addr;
	long got;

	mapping = special_mapping_alloc(test, PMD_ORDER, true, false);
	KUNIT_ASSERT_NOT_NULL(test, mapping);
	KUNIT_ASSERT_EQ(test, special_publish(mapping), 0);
	memunmap_pages(&mapping->pgmap);
	mapping->mapped = false;
	addr = memremap_pages(&mapping->pgmap, NUMA_NO_NODE);
	KUNIT_ASSERT_FALSE(test, IS_ERR(addr));
	mapping->mapped = true;
	KUNIT_EXPECT_EQ(test, READ_ONCE(mapping->pgmap.gup_state), PGMAP_GUP_DISABLED);
	mmap_read_lock(mapping->mm);
	got = get_user_pages_remote(mapping->mm, PUD_SIZE, 1,
				    FOLL_WRITE, &page, NULL);
	mmap_read_unlock(mapping->mm);
	if (got > 0)
		put_page(page);
	KUNIT_EXPECT_EQ(test, got, -EEXIST);
}

static void special_wrong_owner(struct kunit *test)
{
	struct special_mapping *mapping;
	struct vm_area_struct *vma;
	struct page *page;
	long got;

	mapping = special_mapping_alloc(test, PMD_ORDER, true, false);
	KUNIT_ASSERT_NOT_NULL(test, mapping);
	KUNIT_ASSERT_EQ(test, special_publish(mapping), 0);
	mmap_write_lock(mapping->mm);
	vma = vma_lookup(mapping->mm, PUD_SIZE);
	vma->vm_ops = &special_foreign_vm_ops;
	mmap_write_unlock(mapping->mm);
	mmap_read_lock(mapping->mm);
	got = get_user_pages_remote(mapping->mm, PUD_SIZE, 1,
				    FOLL_WRITE, &page, NULL);
	mmap_read_unlock(mapping->mm);
	if (got > 0)
		put_page(page);
	KUNIT_EXPECT_EQ(test, got, -EEXIST);
}

static void special_no_vma_opt_in(struct kunit *test)
{
	struct special_mapping *mapping;
	struct vm_area_struct *vma;
	struct page *page;
	long got;

	mapping = special_mapping_alloc(test, PMD_ORDER, true, false);
	KUNIT_ASSERT_NOT_NULL(test, mapping);
	KUNIT_ASSERT_EQ(test, special_publish(mapping), 0);
	mmap_write_lock(mapping->mm);
	vma = vma_lookup(mapping->mm, PUD_SIZE);
	vma->vm_ops = &special_unowned_vm_ops;
	mmap_write_unlock(mapping->mm);
	mmap_read_lock(mapping->mm);
	got = get_user_pages_remote(mapping->mm, PUD_SIZE, 1,
				    FOLL_WRITE, &page, NULL);
	mmap_read_unlock(mapping->mm);
	if (got > 0)
		put_page(page);
	KUNIT_EXPECT_EQ(test, got, -EEXIST);
}

static void special_incomplete_folio(struct kunit *test)
{
	struct dev_pagemap *pgmap;
	void *addr;

	pgmap = kunit_kzalloc(test, sizeof(*pgmap), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pgmap);
	pgmap->range.start = test_start + PAGE_SIZE;
	pgmap->range.end = test_start + TEST_SIZE - 1;
	pgmap->nr_range = 1;
	pgmap->type = MEMORY_DEVICE_GENERIC;
	pgmap->flags = PGMAP_FOLIO_LIFETIME;
	pgmap->owner = (void *)&special_owner;
	pgmap->vmemmap_shift = PMD_ORDER;
	addr = memremap_pages(pgmap, NUMA_NO_NODE);
	if (!IS_ERR(addr))
		memunmap_pages(pgmap);
	KUNIT_EXPECT_EQ(test, PTR_ERR_OR_ZERO(addr), -EINVAL);
}

static void special_interior_overlap(struct kunit *test)
{
	struct special_mapping *mapping;
	struct dev_pagemap *pgmap, *found;
	void *addr;

	mapping = special_mapping_alloc(test, PMD_ORDER, true, false);
	KUNIT_ASSERT_NOT_NULL(test, mapping);
	pgmap = kunit_kzalloc(test, sizeof(*pgmap), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pgmap);
	pgmap->range.start = test_start - SZ_2M;
	pgmap->range.end = test_start + TEST_SIZE + SZ_2M - 1;
	pgmap->nr_range = 1;
	pgmap->type = MEMORY_DEVICE_GENERIC;
	addr = memremap_pages(pgmap, NUMA_NO_NODE);
	if (!IS_ERR(addr))
		memunmap_pages(pgmap);
	KUNIT_ASSERT_EQ(test, PTR_ERR_OR_ZERO(addr), -EBUSY);
	found = get_dev_pagemap(mapping->pfn);
	KUNIT_EXPECT_PTR_EQ(test, found, &mapping->pgmap);
	if (found)
		put_dev_pagemap(found);
}

static void special_without_memmap(struct kunit *test)
{
	struct special_mapping *mapping;
	struct page *page;
	long got;

	mapping = special_mapping_alloc(test, PMD_ORDER, true, false);
	KUNIT_ASSERT_NOT_NULL(test, mapping);
	mapping->pfn = PHYS_PFN(test_start + SZ_512M);
	if (pfn_valid(mapping->pfn)) {
		kunit_skip(test, "test PFN already has a populated memmap section");
		return;
	}
	mmap_read_lock(mapping->mm);
	got = get_user_pages_remote(mapping->mm, PUD_SIZE, 1,
				    FOLL_WRITE, &page, NULL);
	mmap_read_unlock(mapping->mm);
	if (got > 0)
		put_page(page);
	KUNIT_EXPECT_EQ(test, got, -EEXIST);
}

static void special_rejected(struct kunit *test, bool opt_in,
			     bool shared, bool writable)
{
	struct special_mapping *mapping;
	struct vm_area_struct *vma;
	struct page *page;
	long got;

	mapping = special_mapping_alloc(test, PMD_ORDER, true, false);
	KUNIT_ASSERT_NOT_NULL(test, mapping);
	if (opt_in)
		KUNIT_ASSERT_EQ(test, special_publish(mapping), 0);
	mmap_write_lock(mapping->mm);
	vma = vma_lookup(mapping->mm, PUD_SIZE);
	if (!shared)
		vm_flags_clear(vma, VM_SHARED | VM_MAYSHARE);
	if (!writable)
		vm_flags_clear(vma, VM_WRITE | VM_MAYWRITE);
	vma->vm_page_prot = vm_get_page_prot(vma->vm_flags);
	mmap_write_unlock(mapping->mm);
	mmap_read_lock(mapping->mm);
	got = get_user_pages_remote(mapping->mm, PUD_SIZE, 1,
				    shared ? FOLL_WRITE : 0, &page, NULL);
	mmap_read_unlock(mapping->mm);
	if (got > 0)
		put_page(page);
	KUNIT_EXPECT_EQ(test, got, writable ? -EEXIST : -EFAULT);
}

static void special_no_opt_in(struct kunit *test)
{
	special_rejected(test, false, true, true);
}

static void special_private(struct kunit *test)
{
	special_rejected(test, true, false, true);
}

static void special_private_cow(struct kunit *test)
{
	struct special_mapping *mapping;
	struct vm_area_struct *vma;
	struct page *page;
	long got;

	mapping = special_mapping_alloc(test, PMD_ORDER, true, false);
	KUNIT_ASSERT_NOT_NULL(test, mapping);
	KUNIT_ASSERT_EQ(test, special_publish(mapping), 0);
	mmap_write_lock(mapping->mm);
	vma = vma_lookup(mapping->mm, PUD_SIZE);
	vm_flags_clear(vma, VM_SHARED | VM_MAYSHARE);
	vma->vm_page_prot = vm_get_page_prot(vma->vm_flags);
	mmap_write_unlock(mapping->mm);
	kthread_use_mm(mapping->mm);
	mmap_read_lock(mapping->mm);
	got = pin_user_pages_remote(mapping->mm, PUD_SIZE, 1,
				    FOLL_WRITE, &page, NULL);
	mmap_read_unlock(mapping->mm);
	kthread_unuse_mm(mapping->mm);
	KUNIT_EXPECT_EQ(test, got, 1);
	if (got > 0) {
		KUNIT_EXPECT_TRUE(test, PageAnon(page));
		KUNIT_EXPECT_FALSE(test, is_zone_device_page(page));
		unpin_user_page(page);
	}
}

static void special_read_only(struct kunit *test)
{
	special_rejected(test, true, true, false);
}

static void special_pin_survives_unmap(struct kunit *test)
{
	struct special_mapping *mapping;
	struct page *page;
	struct folio *folio;
	long got;
	int refs;

	mapping = special_mapping_alloc(test, PMD_ORDER, true, false);
	KUNIT_ASSERT_NOT_NULL(test, mapping);
	KUNIT_ASSERT_EQ(test, special_publish(mapping), 0);
	folio = page_folio(mapping->backing);
	refs = folio_ref_count(folio);
	mmap_read_lock(mapping->mm);
	got = pin_user_pages_remote(mapping->mm, PUD_SIZE, 1,
				    FOLL_WRITE, &page, NULL);
	mmap_read_unlock(mapping->mm);
	KUNIT_ASSERT_EQ(test, got, 1);
	mmput(mapping->mm);
	mapping->mm = NULL;
	KUNIT_EXPECT_TRUE(test, folio_maybe_dma_pinned(folio));
	unpin_user_page(page);
	KUNIT_EXPECT_EQ(test, folio_ref_count(folio), refs);
}

static void special_fast_fallback(struct kunit *test)
{
	struct special_mapping *mapping;
	struct page *pages[8];
	struct folio *folio;
	long got;
	int refs;

	mapping = special_mapping_alloc(test, PMD_ORDER, true, false);
	KUNIT_ASSERT_NOT_NULL(test, mapping);
	KUNIT_ASSERT_EQ(test, special_publish(mapping), 0);
	folio = page_folio(mapping->backing);
	refs = folio_ref_count(folio);
	kthread_use_mm(mapping->mm);
	/* Populate the entry, then prove fast-only GUP refuses it. */
	mmap_read_lock(mapping->mm);
	got = get_user_pages_remote(mapping->mm, PUD_SIZE + PAGE_SIZE, 1,
				    FOLL_WRITE, pages, NULL);
	mmap_read_unlock(mapping->mm);
	if (got > 0)
		put_page(pages[0]);
	KUNIT_EXPECT_EQ(test, got, 1);
	got = get_user_pages_fast_only(PUD_SIZE + PAGE_SIZE, ARRAY_SIZE(pages),
				       FOLL_WRITE, pages);
	if (got > 0)
		release_pages(pages, got);
	KUNIT_EXPECT_EQ(test, got, 0);
	got = pin_user_pages_fast(PUD_SIZE + PAGE_SIZE, ARRAY_SIZE(pages),
				  FOLL_WRITE, pages);
	kthread_unuse_mm(mapping->mm);
	KUNIT_EXPECT_EQ(test, got, ARRAY_SIZE(pages));
	if (got > 0)
		unpin_user_pages(pages, got);
	KUNIT_EXPECT_EQ(test, folio_ref_count(folio), refs);
}

static void special_huge_zero(struct kunit *test)
{
	struct special_mapping *mapping;
	struct page *page;
	long got;

	if (!hugepage_global_enabled()) {
		kunit_skip(test, "THP policy disabled");
		return;
	}
	mapping = special_mapping_alloc(test, PMD_ORDER, true, false);
	KUNIT_ASSERT_NOT_NULL(test, mapping);
	mapping->zero = true;
	mmap_read_lock(mapping->mm);
	got = get_user_pages_remote(mapping->mm, PUD_SIZE, 1, 0, &page, NULL);
	mmap_read_unlock(mapping->mm);
	KUNIT_EXPECT_EQ(test, got, 1);
	if (got > 0) {
		KUNIT_EXPECT_TRUE(test, is_huge_zero_pfn(page_to_pfn(page)));
		put_page(page);
	}
}

static int special_test_init(struct kunit *test)
{
	if (!test_start ||
	    !IS_ALIGNED(test_start, PUD_SIZE) ||
	    test_start > ULONG_MAX - PUD_SIZE - PMD_SIZE ||
	    e820__get_entry_type(test_start - PMD_SIZE,
				 test_start + PUD_SIZE + PMD_SIZE) != E820_TYPE_RESERVED ||
	    region_intersects(test_start - PMD_SIZE, TEST_RESERVE_SIZE,
			      IORESOURCE_SYSTEM_RAM, IORES_DESC_NONE) != REGION_DISJOINT) {
		kunit_skip(test, "reserve 1028 MiB and set gup_special.test_start");
		return 0;
	}
	return 0;
}

static struct kunit_case special_gup_cases[] = {
	KUNIT_CASE(special_pte),
	KUNIT_CASE(special_pmd),
	KUNIT_CASE(special_pmd_small_folios),
	KUNIT_CASE(special_pmd_large_folio),
	KUNIT_CASE(special_pmd_gigabyte_folio),
	KUNIT_CASE(special_pud),
	KUNIT_CASE(special_registration_race),
	KUNIT_CASE(special_registration_rollback),
	KUNIT_CASE(special_pin_retirement),
	KUNIT_CASE(special_get_retirement),
	KUNIT_CASE(special_reuse_unpublished),
	KUNIT_CASE(special_wrong_owner),
	KUNIT_CASE(special_no_vma_opt_in),
	KUNIT_CASE(special_incomplete_folio),
	KUNIT_CASE(special_interior_overlap),
	KUNIT_CASE(special_without_memmap),
	KUNIT_CASE(special_no_opt_in),
	KUNIT_CASE(special_private),
	KUNIT_CASE(special_private_cow),
	KUNIT_CASE(special_read_only),
	KUNIT_CASE(special_pin_survives_unmap),
	KUNIT_CASE(special_fast_fallback),
	KUNIT_CASE(special_huge_zero),
	{}
};

static struct kunit_suite special_gup_suite = {
	.name = "gup-special",
	.init = special_test_init,
	.test_cases = special_gup_cases,
};

kunit_test_suite(special_gup_suite);

MODULE_LICENSE("GPL");
