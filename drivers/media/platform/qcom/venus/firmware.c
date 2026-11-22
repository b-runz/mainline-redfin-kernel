// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2017 Linaro Ltd.
 */

#include <linux/device.h>
#include <linux/firmware.h>
#include <linux/kernel.h>
#include <linux/iommu.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/of_device.h>
#include <linux/firmware/qcom/qcom_pas.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/sizes.h>
#include <linux/soc/qcom/mdt_loader.h>

#include "core.h"
#include "firmware.h"
#include "hfi_venus_io.h"

#define VENUS_PAS_ID			9
#define VENUS_FW_MEM_SIZE		(6 * SZ_1M)
#define VENUS_FW_START_ADDR		0x0

static void venus_reset_cpu(struct venus_core *core)
{
	u32 fw_size = core->fw.mapped_mem_size;
	void __iomem *wrapper_base;

	if (IS_IRIS2(core) || IS_IRIS2_1(core))
		wrapper_base = core->wrapper_tz_base;
	else
		wrapper_base = core->wrapper_base;

	writel(0, wrapper_base + WRAPPER_FW_START_ADDR);
	writel(fw_size, wrapper_base + WRAPPER_FW_END_ADDR);
	writel(0, wrapper_base + WRAPPER_CPA_START_ADDR);
	writel(fw_size, wrapper_base + WRAPPER_CPA_END_ADDR);
	writel(fw_size, wrapper_base + WRAPPER_NONPIX_START_ADDR);
	writel(fw_size, wrapper_base + WRAPPER_NONPIX_END_ADDR);

	if (IS_IRIS2(core) || IS_IRIS2_1(core)) {
		/* Bring XTSS out of reset */
		writel(0, wrapper_base + WRAPPER_TZ_XTSS_SW_RESET);
	} else {
		writel(0x0, wrapper_base + WRAPPER_CPU_CGC_DIS);
		writel(0x0, wrapper_base + WRAPPER_CPU_CLOCK_CONFIG);

		/* Bring ARM9 out of reset */
		writel(0, wrapper_base + WRAPPER_A9SS_SW_RESET);
	}
}

int venus_set_hw_state(struct venus_core *core, bool resume)
{
	int ret;

	if (core->use_tz) {
		ret = qcom_pas_set_remote_state(resume, 0);
		if (resume && ret == -EINVAL)
			ret = 0;
		return ret;
	}

	if (resume) {
		venus_reset_cpu(core);
	} else {
		if (IS_IRIS2(core) || IS_IRIS2_1(core))
			writel(WRAPPER_XTSS_SW_RESET_BIT,
			       core->wrapper_tz_base + WRAPPER_TZ_XTSS_SW_RESET);
		else
			writel(WRAPPER_A9SS_SW_RESET_BIT,
			       core->wrapper_base + WRAPPER_A9SS_SW_RESET);
	}

	return 0;
}

static int venus_load_fw(struct venus_core *core, const char *fwname,
			 phys_addr_t *mem_phys, size_t *mem_size)
{
	const struct firmware *mdt;
	struct resource res;
	struct device *dev;
	ssize_t fw_size;
	void *mem_va;
	int ret;

	*mem_phys = 0;
	*mem_size = 0;

	dev = core->dev;
	ret = of_reserved_mem_region_to_resource(dev->of_node, 0, &res);
	if (ret) {
		dev_err(dev, "failed to lookup reserved memory-region\n");
		return -EINVAL;
	}

	ret = request_firmware(&mdt, fwname, dev);
	if (ret < 0)
		return ret;

	fw_size = qcom_mdt_get_size(mdt);
	if (fw_size < 0) {
		ret = fw_size;
		goto err_release_fw;
	}

	*mem_phys = res.start;
	*mem_size = resource_size(&res);

	if (*mem_size < fw_size || fw_size > VENUS_FW_MEM_SIZE) {
		ret = -EINVAL;
		goto err_release_fw;
	}

	mem_va = memremap(*mem_phys, *mem_size, MEMREMAP_WC);
	if (!mem_va) {
		dev_err(dev, "unable to map memory region %pa size %#zx\n", mem_phys, *mem_size);
		ret = -ENOMEM;
		goto err_release_fw;
	}

	if (core->use_tz)
		ret = qcom_mdt_load(dev, mdt, fwname, VENUS_PAS_ID,
				    mem_va, *mem_phys, *mem_size, NULL);
	else
		ret = qcom_mdt_load_no_init(dev, mdt, fwname, mem_va,
					    *mem_phys, *mem_size, NULL);

	memunmap(mem_va);
err_release_fw:
	release_firmware(mdt);
	return ret;
}

static int venus_boot_no_tz(struct venus_core *core, phys_addr_t mem_phys,
			    size_t mem_size)
{
	struct iommu_domain *iommu;
	struct device *dev;
	int ret;

	dev = core->fw.dev;
	if (!dev)
		return -EPROBE_DEFER;

	iommu = core->fw.iommu_domain;
	core->fw.mapped_mem_size = mem_size;

	ret = iommu_map(iommu, VENUS_FW_START_ADDR, mem_phys, mem_size,
			IOMMU_READ | IOMMU_WRITE | IOMMU_PRIV, GFP_KERNEL);
	if (ret) {
		dev_err(dev, "could not map video firmware region\n");
		return ret;
	}

	venus_reset_cpu(core);

	return 0;
}

static int venus_shutdown_no_tz(struct venus_core *core)
{
	const size_t mapped = core->fw.mapped_mem_size;
	struct iommu_domain *iommu;
	size_t unmapped;
	u32 reg;
	struct device *dev = core->fw.dev;
	void __iomem *wrapper_base = core->wrapper_base;
	void __iomem *wrapper_tz_base = core->wrapper_tz_base;

	if (IS_IRIS2(core) || IS_IRIS2_1(core)) {
		/* Assert the reset to XTSS */
		reg = readl(wrapper_tz_base + WRAPPER_TZ_XTSS_SW_RESET);
		reg |= WRAPPER_XTSS_SW_RESET_BIT;
		writel(reg, wrapper_tz_base + WRAPPER_TZ_XTSS_SW_RESET);
	} else {
		/* Assert the reset to ARM9 */
		reg = readl(wrapper_base + WRAPPER_A9SS_SW_RESET);
		reg |= WRAPPER_A9SS_SW_RESET_BIT;
		writel(reg, wrapper_base + WRAPPER_A9SS_SW_RESET);
	}

	iommu = core->fw.iommu_domain;

	if (core->fw.mapped_mem_size && iommu) {
		unmapped = iommu_unmap(iommu, VENUS_FW_START_ADDR, mapped);

		if (unmapped != mapped)
			dev_err(dev, "failed to unmap firmware\n");
		else
			core->fw.mapped_mem_size = 0;
	}

	return 0;
}

int venus_firmware_cfg(struct venus_core *core)
{
	void __iomem *cpu_cs_base = core->cpu_cs_base;

	if (IS_AR50_LITE(core))
		writel(CPU_CS_VCICMD_ARP_OFF, cpu_cs_base + CPU_CS_VCICMD);

	return 0;
}

int venus_boot(struct venus_core *core)
{
	struct device *dev = core->dev;
	const struct venus_resources *res = core->res;
	const char *fwpath = NULL;
	phys_addr_t mem_phys;
	size_t mem_size;
	int ret;

	if (!IS_ENABLED(CONFIG_QCOM_MDT_LOADER) ||
	    (core->use_tz && !qcom_pas_is_available()))
		return -EPROBE_DEFER;

	ret = of_property_read_string_index(dev->of_node, "firmware-name", 0,
					    &fwpath);
	if (ret)
		fwpath = core->res->fwname;

	ret = venus_load_fw(core, fwpath, &mem_phys, &mem_size);
	if (ret) {
		dev_err(dev, "fail to load video firmware\n");
		return -EINVAL;
	}

	core->fw.mem_size = mem_size;
	core->fw.mem_phys = mem_phys;

	if (core->use_tz)
		ret = qcom_pas_auth_and_reset(VENUS_PAS_ID);
	else
		ret = venus_boot_no_tz(core, mem_phys, mem_size);

	if (ret)
		return ret;

	if (core->use_tz && res->cp_size) {
		/*
		 * Clues for porting using downstream data:
		 * cp_start = 0
		 * cp_size = venus_ns/virtual-addr-pool[0] - yes, address and not size!
		 *   This works, as the non-secure context bank is placed
		 *   contiguously right after the Content Protection region.
		 *
		 * cp_nonpixel_start = venus_sec_non_pixel/virtual-addr-pool[0]
		 * cp_nonpixel_size = venus_sec_non_pixel/virtual-addr-pool[1]
		 */
		ret = qcom_scm_mem_protect_video_var(res->cp_start,
						     res->cp_size,
						     res->cp_nonpixel_start,
						     res->cp_nonpixel_size);
		if (ret) {
			qcom_pas_shutdown(VENUS_PAS_ID);
			dev_err(dev, "set virtual address ranges fail (%d)\n",
				ret);
			return ret;
		}
	}

	return 0;
}

int venus_shutdown(struct venus_core *core)
{
	int ret;

	if (core->use_tz)
		ret = qcom_pas_shutdown(VENUS_PAS_ID);
	else
		ret = venus_shutdown_no_tz(core);

	return ret;
}

int venus_firmware_check(struct venus_core *core)
{
	const struct firmware_version *req = core->res->min_fw;
	const struct firmware_version *run = &core->venus_ver;

	if (!req)
		return 0;

	if (!is_fw_rev_or_newer(core, req->major, req->minor, req->rev))
		goto error;

	return 0;
error:
	dev_err(core->dev, "Firmware v%d.%d.%d < v%d.%d.%d\n",
		run->major, run->minor, run->rev,
		req->major, req->minor, req->rev);

	return -EINVAL;
}

int venus_firmware_init(struct venus_core *core)
{
	struct platform_device_info info;
	struct iommu_domain *iommu_dom;
	struct platform_device *pdev;
	struct device_node *np;
	int ret;

	np = of_get_child_by_name(core->dev->of_node, "video-firmware");
	if (!np) {
		core->use_tz = true;
		return 0;
	}

	memset(&info, 0, sizeof(info));
	info.fwnode = &np->fwnode;
	info.parent = core->dev;
	info.name = np->name;
	info.dma_mask = DMA_BIT_MASK(32);

	pdev = platform_device_register_full(&info);
	if (IS_ERR(pdev)) {
		of_node_put(np);
		return PTR_ERR(pdev);
	}

	pdev->dev.of_node = np;

	ret = of_dma_configure(&pdev->dev, np, true);
	if (ret) {
		dev_err(core->dev, "dma configure fail\n");
		goto err_unregister;
	}

	core->fw.dev = &pdev->dev;

	iommu_dom = iommu_paging_domain_alloc(core->fw.dev);
	if (IS_ERR(iommu_dom)) {
		dev_err(core->fw.dev, "Failed to allocate iommu domain\n");
		ret = PTR_ERR(iommu_dom);
		goto err_unregister;
	}

	ret = iommu_attach_device(iommu_dom, core->fw.dev);
	if (ret) {
		dev_err(core->fw.dev, "could not attach device\n");
		goto err_iommu_free;
	}

	core->fw.iommu_domain = iommu_dom;

	of_node_put(np);

	return 0;

err_iommu_free:
	iommu_domain_free(iommu_dom);
err_unregister:
	platform_device_unregister(pdev);
	of_node_put(np);
	return ret;
}

/* inside the content-protection non-pixel range TZ sets up (cp_nonpixel_*) */
#define VENUS_SECNP_IOVA	0x10000000

static int venus_secnp_assign(struct venus_core *core, bool to_vm)
{
	struct venus_secnp *s = &core->secnp;
	struct qcom_scm_vmperm perm = {
		.vmid = to_vm ? s->vmid : QCOM_SCM_VMID_HLOS,
		.perm = to_vm ? QCOM_SCM_PERM_RW : QCOM_SCM_PERM_RWX,
	};
	u64 src = to_vm ? BIT(QCOM_SCM_VMID_HLOS) : BIT(s->vmid);

	return qcom_scm_assign_mem(s->phys, s->size, &src, &perm, 1);
}

/*
 * IRIS1 (SM7250): the encoder's CVP core reads its INTERNAL_PERSIST buffer
 * through the secure non-pixel stream ID, even in a non-secure session, as
 * downstream allocates it (CP_NON_PIXEL). Give that stream ID its own domain
 * ("non-pixel" child: iommus, qcom,iommu-vmid, memory-region), hand a no-map
 * carveout to the VM and map it once; encoder PERSIST buffers come from it.
 * Without it the encoder is not registered (see venc_probe()).
 */
void venus_secnp_init(struct venus_core *core)
{
	struct venus_secnp *s = &core->secnp;
	struct platform_device_info info = {};
	struct device *dev = core->dev;
	struct platform_device *pdev;
	struct iommu_domain *domain;
	struct device_node *np, *mem;
	struct reserved_mem *rmem;
	int ret;

	np = of_get_child_by_name(dev->of_node, "non-pixel");
	if (!np)
		return;

	mem = of_parse_phandle(np, "memory-region", 0);
	rmem = mem ? of_reserved_mem_lookup(mem) : NULL;
	of_node_put(mem);
	if (!rmem || of_property_read_u32(np, "qcom,iommu-vmid", &s->vmid)) {
		dev_err(dev, "non-pixel: needs memory-region and qcom,iommu-vmid\n");
		goto put_node;
	}

	info.fwnode = &np->fwnode;
	info.parent = dev;
	info.name = np->name;
	info.dma_mask = DMA_BIT_MASK(32);
	pdev = platform_device_register_full(&info);
	if (IS_ERR(pdev))
		goto put_node;
	pdev->dev.of_node = np;

	ret = of_dma_configure(&pdev->dev, np, true);
	if (ret)
		goto err_unregister;

	domain = iommu_paging_domain_alloc(&pdev->dev);
	if (IS_ERR(domain)) {
		ret = PTR_ERR(domain);
		goto err_unregister;
	}
	ret = iommu_attach_device(domain, &pdev->dev);
	if (ret)
		goto err_domain_free;

	s->phys = rmem->base;
	s->size = rmem->size;
	s->iova = VENUS_SECNP_IOVA;
	ret = venus_secnp_assign(core, true);
	if (ret)
		goto err_detach;

	ret = iommu_map(domain, s->iova, s->phys, s->size,
			IOMMU_READ | IOMMU_WRITE, GFP_KERNEL);
	if (ret)
		goto err_unassign;

	s->pool = gen_pool_create(PAGE_SHIFT, -1);
	if (!s->pool) {
		ret = -ENOMEM;
		goto err_unmap;
	}
	ret = gen_pool_add(s->pool, s->iova, s->size, -1);
	if (ret)
		goto err_pool;

	s->dev = &pdev->dev;
	s->iommu_domain = domain;
	of_node_put(np);
	dev_info(dev, "non-pixel bank: %zu KiB for VM %u\n", s->size / SZ_1K, s->vmid);
	return;

err_pool:
	gen_pool_destroy(s->pool);
	s->pool = NULL;
err_unmap:
	iommu_unmap(domain, s->iova, s->size);
err_unassign:
	if (venus_secnp_assign(core, false))
		dev_err(dev, "non-pixel: carveout stays with VM %u\n", s->vmid);
err_detach:
	iommu_detach_device(domain, &pdev->dev);
err_domain_free:
	iommu_domain_free(domain);
err_unregister:
	platform_device_unregister(pdev);
	dev_err(dev, "non-pixel bank failed: %d\n", ret);
put_node:
	of_node_put(np);
}

void venus_secnp_deinit(struct venus_core *core)
{
	struct venus_secnp *s = &core->secnp;

	if (!s->dev)
		return;

	/* all sessions are gone: every buffer is back in the pool */
	gen_pool_destroy(s->pool);
	s->pool = NULL;
	iommu_unmap(s->iommu_domain, s->iova, s->size);
	if (venus_secnp_assign(core, false))
		dev_err(core->dev, "non-pixel: carveout stays with VM %u\n", s->vmid);
	iommu_detach_device(s->iommu_domain, s->dev);
	iommu_domain_free(s->iommu_domain);
	platform_device_unregister(to_platform_device(s->dev));
	s->dev = NULL;
}

void venus_firmware_deinit(struct venus_core *core)
{
	struct iommu_domain *iommu;

	if (!core->fw.dev)
		return;

	iommu = core->fw.iommu_domain;

	iommu_detach_device(iommu, core->fw.dev);

	if (core->fw.iommu_domain) {
		iommu_domain_free(iommu);
		core->fw.iommu_domain = NULL;
	}

	platform_device_unregister(to_platform_device(core->fw.dev));
}
