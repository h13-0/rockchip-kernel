// SPDX-License-Identifier: GPL-2.0-only
/*
 * Crypto acceleration support for Rockchip RK3288
 *
 * Copyright (c) 2015, Fuzhou Rockchip Electronics Co., Ltd
 *
 * Author: Zain Wang <zain.wang@rock-chips.com>
 *
 * Some ideas are from marvell-cesa.c and s5p-sss.c driver.
 */

#include "rk3288_crypto.h"
#include <crypto/engine.h>
#include <crypto/internal/hash.h>
#include <crypto/internal/skcipher.h>
#include <linux/clk.h>
#include <linux/dma-mapping.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/kernel.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/reset.h>
#include <linux/spinlock.h>

static struct rockchip_ip rocklist = {
	.dev_list = LIST_HEAD_INIT(rocklist.dev_list),
	.lock = __SPIN_LOCK_UNLOCKED(rocklist.lock),
};

/* Serialize first registration and last removal across both instances. */
static DEFINE_MUTEX(rk_crypto_devs_lock);
#ifdef CONFIG_CRYPTO_DEV_ROCKCHIP_TRNG
static struct rk_crypto_info *rk_trng;
#endif

void rk_crypto_put(struct rk_crypto_info *rk)
{
	if (refcount_dec_and_test(&rk->users))
		complete(&rk->drained);
}

int rk_crypto_enqueue(struct crypto_async_request *req, struct rk_crypto_info **dev)
{
	struct rk_crypto_info *rk;
	int ret;

	scoped_guard(spinlock_bh, &rocklist.lock) {
		rk = list_first_entry_or_null(&rocklist.dev_list,
					      struct rk_crypto_info, list);
		if (!rk)
			return -ENODEV;
		list_rotate_left(&rocklist.dev_list);
		refcount_inc(&rk->users);
	}

	*dev = rk;
	if (crypto_tfm_alg_type(req->tfm) == CRYPTO_ALG_TYPE_AHASH)
		ret = crypto_transfer_hash_request_to_engine(rk->engine, ahash_request_cast(req));
	else
		ret = crypto_transfer_skcipher_request_to_engine(rk->engine,
							 skcipher_request_cast(req));

	/* A backlogged request also owns its reference. */
	if (ret != -EINPROGRESS && ret != -EBUSY)
		rk_crypto_put(rk);

	return ret;
}

/*
 * Power management strategy: The device is suspended until a request
 * is handled. For avoiding suspend/resume yoyo, the autosuspend is set to 2s.
 */
static int rk_crypto_pm_suspend(struct device *dev)
{
	struct rk_crypto_info *rkdev = dev_get_drvdata(dev);
	int ret;

	ret = reset_control_assert(rkdev->rst);
	if (ret)
		return ret;

	clk_bulk_disable_unprepare(rkdev->num_clks, rkdev->clks);
	return 0;
}

static int rk_crypto_pm_resume(struct device *dev)
{
	struct rk_crypto_info *rkdev = dev_get_drvdata(dev);
	int ret;

	ret = clk_bulk_prepare_enable(rkdev->num_clks, rkdev->clks);
	if (ret)
		return ret;

	ret = reset_control_deassert(rkdev->rst);
	if (ret)
		clk_bulk_disable_unprepare(rkdev->num_clks, rkdev->clks);
	return ret;
}

static const struct dev_pm_ops rk_crypto_pm_ops = {
	SET_RUNTIME_PM_OPS(rk_crypto_pm_suspend, rk_crypto_pm_resume, NULL)
};

static int rk_crypto_pm_init(struct rk_crypto_info *rkdev)
{
	int err;

	pm_runtime_use_autosuspend(rkdev->dev);
	pm_runtime_set_autosuspend_delay(rkdev->dev, 2000);

	err = pm_runtime_set_suspended(rkdev->dev);
	if (err)
		return err;
	pm_runtime_enable(rkdev->dev);
	return err;
}

static void rk_crypto_pm_exit(struct rk_crypto_info *rkdev)
{
	pm_runtime_disable(rkdev->dev);
	if (!pm_runtime_status_suspended(rkdev->dev))
		rk_crypto_pm_suspend(rkdev->dev);
	pm_runtime_dont_use_autosuspend(rkdev->dev);
}

/* The RK3399 engine owns its three CRU resets exclusively. */
void rk_crypto_reset(struct rk_crypto_info *rk)
{
	CRYPTO_WRITE(rk, RK_CRYPTO_INTENA, 0);
	synchronize_irq(rk->irq);
	reset_control_assert(rk->rst);
	usleep_range(10, 20);
	reset_control_deassert(rk->rst);
}

int rk_crypto_wait_dma(struct rk_crypto_info *rk)
{
	int ret;

	if (!wait_for_completion_timeout(&rk->complete, msecs_to_jiffies(2000)))
		ret = -ETIMEDOUT;
	else if (!rk->status)
		ret = -EIO;
	else
		return 0;

	/* Stop the engine before its caller releases the DMA mappings. */
	rk_crypto_reset(rk);
	return ret;
}

static irqreturn_t rk_crypto_irq_handle(int irq, void *dev_id)
{
	struct rk_crypto_info *dev  = platform_get_drvdata(dev_id);
	u32 interrupt_status;

	interrupt_status = CRYPTO_READ(dev, RK_CRYPTO_INTSTS);
	interrupt_status &= RK_CRYPTO_HRDMA_ERR_INT | RK_CRYPTO_HRDMA_DONE_INT |
			    RK_CRYPTO_BCDMA_ERR_INT | RK_CRYPTO_BCDMA_DONE_INT;
	if (!interrupt_status)
		return IRQ_NONE;
	CRYPTO_WRITE(dev, RK_CRYPTO_INTSTS, interrupt_status);

	dev->status = 1;
	if (interrupt_status & (RK_CRYPTO_HRDMA_ERR_INT | RK_CRYPTO_BCDMA_ERR_INT)) {
		dev_warn(dev->dev, "DMA Error\n");
		dev->status = 0;
	}
	complete(&dev->complete);

	return IRQ_HANDLED;
}

static struct rk_crypto_tmp *rk_cipher_algs[] = {
	&rk_ecb_aes_alg,
	&rk_cbc_aes_alg,
	&rk_ecb_des_alg,
	&rk_cbc_des_alg,
	&rk_ecb_des3_ede_alg,
	&rk_cbc_des3_ede_alg,
	&rk_ahash_sha1,
	&rk_ahash_sha256,
	&rk_ahash_md5,
};

static int rk_crypto_debugfs_show(struct seq_file *seq, void *v)
{
	struct rk_crypto_info *dd;
	unsigned int i;

	spin_lock_bh(&rocklist.lock);
	list_for_each_entry(dd, &rocklist.dev_list, list) {
		seq_printf(seq, "%s %s requests: %lu\n",
			   dev_driver_string(dd->dev), dev_name(dd->dev),
			   dd->nreq);
#ifdef CONFIG_CRYPTO_DEV_ROCKCHIP_TRNG
		seq_printf(seq, "HWRNG: %lu %lu\n",
			   dd->hwrng_stat_req, dd->hwrng_stat_bytes);
#endif
	}
	spin_unlock_bh(&rocklist.lock);

	for (i = 0; i < ARRAY_SIZE(rk_cipher_algs); i++) {
		switch (rk_cipher_algs[i]->type) {
		case CRYPTO_ALG_TYPE_SKCIPHER:
			seq_printf(seq, "%s %s reqs=%lu fallback=%lu\n",
				   rk_cipher_algs[i]->alg.skcipher.base.base.cra_driver_name,
				   rk_cipher_algs[i]->alg.skcipher.base.base.cra_name,
				   rk_cipher_algs[i]->stat_req, rk_cipher_algs[i]->stat_fb);
			seq_printf(seq, "\tfallback due to length: %lu\n",
				   rk_cipher_algs[i]->stat_fb_len);
			seq_printf(seq, "\tfallback due to alignment: %lu\n",
				   rk_cipher_algs[i]->stat_fb_align);
			seq_printf(seq, "\tfallback due to SGs: %lu\n",
				   rk_cipher_algs[i]->stat_fb_sgdiff);
			break;
		case CRYPTO_ALG_TYPE_AHASH:
			seq_printf(seq, "%s %s reqs=%lu fallback=%lu\n",
				   rk_cipher_algs[i]->alg.hash.base.halg.base.cra_driver_name,
				   rk_cipher_algs[i]->alg.hash.base.halg.base.cra_name,
				   rk_cipher_algs[i]->stat_req, rk_cipher_algs[i]->stat_fb);
			break;
		}
	}
	return 0;
}

DEFINE_SHOW_ATTRIBUTE(rk_crypto_debugfs);

static void register_debugfs(struct rk_crypto_info *crypto_info)
{
	struct dentry *dbgfs_dir __maybe_unused;
	struct dentry *dbgfs_stats __maybe_unused;

	/* Ignore error of debugfs */
	dbgfs_dir = debugfs_create_dir("rk3288_crypto", NULL);
	dbgfs_stats = debugfs_create_file("stats", 0444, dbgfs_dir, &rocklist,
					  &rk_crypto_debugfs_fops);

#ifdef CONFIG_CRYPTO_DEV_ROCKCHIP_DEBUG
	rocklist.dbgfs_dir = dbgfs_dir;
	rocklist.dbgfs_stats = dbgfs_stats;
#endif
}

static void rk_crypto_unregister(unsigned int count)
{
	while (count) {
		struct rk_crypto_tmp *alg = rk_cipher_algs[--count];

		if (alg->type == CRYPTO_ALG_TYPE_SKCIPHER)
			crypto_engine_unregister_skcipher(&alg->alg.skcipher);
		else
			crypto_engine_unregister_ahash(&alg->alg.hash);
	}
}

static int rk_crypto_register(struct rk_crypto_info *crypto_info)
{
	unsigned int i;
	int err = 0;

	for (i = 0; i < ARRAY_SIZE(rk_cipher_algs); i++) {
		switch (rk_cipher_algs[i]->type) {
		case CRYPTO_ALG_TYPE_SKCIPHER:
			dev_info(crypto_info->dev, "Register %s as %s\n",
				 rk_cipher_algs[i]->alg.skcipher.base.base.cra_name,
				 rk_cipher_algs[i]->alg.skcipher.base.base.cra_driver_name);
			err = crypto_engine_register_skcipher(&rk_cipher_algs[i]->alg.skcipher);
			break;
		case CRYPTO_ALG_TYPE_AHASH:
			dev_info(crypto_info->dev, "Register %s as %s\n",
				 rk_cipher_algs[i]->alg.hash.base.halg.base.cra_name,
				 rk_cipher_algs[i]->alg.hash.base.halg.base.cra_driver_name);
			err = crypto_engine_register_ahash(&rk_cipher_algs[i]->alg.hash);
			break;
		default:
			err = -EINVAL;
		}
		if (err)
			goto err_cipher_algs;
	}
	return 0;

err_cipher_algs:
	rk_crypto_unregister(i);
	return err;
}

static const struct of_device_id crypto_of_id_table[] = {
	{ .compatible = "rockchip,rk3399-crypto" },
	{}
};
MODULE_DEVICE_TABLE(of, crypto_of_id_table);

/* Drop the list reference after unlink. Engine stop has a finite timeout. */
static void rk_crypto_drain(struct rk_crypto_info *rk)
{
	rk_crypto_put(rk);
	wait_for_completion(&rk->drained);
	crypto_engine_exit(rk->engine);
	rk_crypto_pm_exit(rk);
}

static int rk_crypto_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct rk_crypto_info *crypto_info, *first;
	int err = 0;

	crypto_info = devm_kzalloc(&pdev->dev,
				   sizeof(*crypto_info), GFP_KERNEL);
	if (!crypto_info) {
		err = -ENOMEM;
		goto err_crypto;
	}

	crypto_info->dev = &pdev->dev;
	platform_set_drvdata(pdev, crypto_info);

	crypto_info->rst = devm_reset_control_array_get_exclusive(dev);
	if (IS_ERR(crypto_info->rst)) {
		err = PTR_ERR(crypto_info->rst);
		goto err_crypto;
	}

	err = reset_control_assert(crypto_info->rst);
	if (err)
		return err;
	usleep_range(10, 20);

	crypto_info->reg = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(crypto_info->reg)) {
		err = PTR_ERR(crypto_info->reg);
		goto err_crypto;
	}

	/* RK3399 requires the master, slave and functional clocks. */
	err = devm_clk_bulk_get_all(dev, &crypto_info->clks);
	if (err < 3)
		return dev_err_probe(dev, err < 0 ? err : -EINVAL,
				     "Missing crypto clocks\n");
	crypto_info->num_clks = err;

	init_completion(&crypto_info->complete);
	mutex_init(&crypto_info->lock);
	crypto_info->irq = platform_get_irq(pdev, 0);
	if (crypto_info->irq < 0) {
		err = crypto_info->irq;
		goto err_crypto;
	}

	err = devm_request_irq(&pdev->dev, crypto_info->irq,
			       rk_crypto_irq_handle, IRQF_SHARED,
			       "rk-crypto", pdev);

	if (err) {
		dev_err(&pdev->dev, "irq request failed.\n");
		goto err_crypto;
	}

	crypto_info->engine = crypto_engine_alloc_init(&pdev->dev, true);
	if (!crypto_info->engine) {
		err = -ENOMEM;
		goto err_crypto;
	}

	err = crypto_engine_start(crypto_info->engine);
	if (err)
		goto err_pm;

	err = rk_crypto_pm_init(crypto_info);
	if (err)
		goto err_pm;

	refcount_set(&crypto_info->users, 1);
	init_completion(&crypto_info->drained);
	mutex_lock(&rk_crypto_devs_lock);
	spin_lock_bh(&rocklist.lock);
	first = list_first_entry_or_null(&rocklist.dev_list,
					 struct rk_crypto_info, list);
	list_add_tail(&crypto_info->list, &rocklist.dev_list);
	spin_unlock_bh(&rocklist.lock);

	if (!first) {
		err = rk_crypto_register(crypto_info);
		if (err) {
			dev_err(dev, "Fail to register crypto algorithms");
			goto err_register_alg;
		}

		register_debugfs(crypto_info);
	}
#ifdef CONFIG_CRYPTO_DEV_ROCKCHIP_TRNG
	if (!rk_trng && !rk3288_hwrng_register(crypto_info))
		rk_trng = crypto_info;
#endif
	mutex_unlock(&rk_crypto_devs_lock);

	return 0;

err_register_alg:
	spin_lock_bh(&rocklist.lock);
	list_del(&crypto_info->list);
	spin_unlock_bh(&rocklist.lock);
	mutex_unlock(&rk_crypto_devs_lock);
	rk_crypto_drain(crypto_info);
	goto err_crypto;
err_pm:
	crypto_engine_exit(crypto_info->engine);
err_crypto:
	dev_err(dev, "Crypto Accelerator not successfully registered\n");
	return err;
}

static void rk_crypto_remove(struct platform_device *pdev)
{
	struct rk_crypto_info *crypto_tmp = platform_get_drvdata(pdev);
	struct rk_crypto_info *first;

	guard(mutex)(&rk_crypto_devs_lock);
#ifdef CONFIG_CRYPTO_DEV_ROCKCHIP_TRNG
	if (crypto_tmp == rk_trng) {
		rk3288_hwrng_unregister(crypto_tmp);
		rk_trng = NULL;
	}
#endif
	spin_lock_bh(&rocklist.lock);
	list_del(&crypto_tmp->list);
	first = list_first_entry_or_null(&rocklist.dev_list,
					 struct rk_crypto_info, list);
	spin_unlock_bh(&rocklist.lock);

	if (!first) {
#ifdef CONFIG_CRYPTO_DEV_ROCKCHIP_DEBUG
		debugfs_remove_recursive(rocklist.dbgfs_dir);
#endif
		rk_crypto_unregister(ARRAY_SIZE(rk_cipher_algs));
	}
	rk_crypto_drain(crypto_tmp);
}

static struct platform_driver crypto_driver = {
	.probe		= rk_crypto_probe,
	.remove_new	= rk_crypto_remove,
	.driver		= {
		.name	= "rk3288-crypto",
		.pm		= &rk_crypto_pm_ops,
		.of_match_table	= crypto_of_id_table,
	},
};

module_platform_driver(crypto_driver);

MODULE_AUTHOR("Zain Wang <zain.wang@rock-chips.com>");
MODULE_DESCRIPTION("Support for Rockchip's cryptographic engine");
MODULE_LICENSE("GPL");
