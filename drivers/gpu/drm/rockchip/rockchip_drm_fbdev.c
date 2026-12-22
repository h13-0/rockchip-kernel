// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) Rockchip Electronics Co., Ltd.
 * Author:Mark Yao <mark.yao@rock-chips.com>
 */

#include <drm/drm.h>
#include <drm/drm_client.h>
#include <drm/drm_fb_helper.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_probe_helper.h>

#include "rockchip_drm_drv.h"
#include "rockchip_drm_gem.h"
#include "rockchip_drm_fb.h"
#include "rockchip_drm_fbdev.h"

#define PREFERRED_BPP		32

static int rockchip_fbdev_mmap(struct fb_info *info,
			       struct vm_area_struct *vma)
{
	struct drm_fb_helper *helper = info->par;
	struct drm_gem_object *obj = helper->fb->obj[0];

	return drm_gem_mmap_obj(obj, obj->size, vma);
}

static void rockchip_fbdev_fini(struct drm_fb_helper *helper)
{
	if (helper->dev->fb_helper == helper)
		drm_fb_helper_fini(helper);
	if (helper->fb)
		drm_framebuffer_put(helper->fb);
	helper->fb = NULL;
}

static void rockchip_fbdev_free(struct drm_fb_helper *helper)
{
	rockchip_fbdev_fini(helper);
	drm_client_release(&helper->client);
	drm_fb_helper_unprepare(helper);
	kfree(helper);
}

static void rockchip_fbdev_destroy(struct fb_info *info)
{
	rockchip_fbdev_free(info->par);
}

static const struct fb_ops rockchip_drm_fbdev_ops = {
	.owner		= THIS_MODULE,
	DRM_FB_HELPER_DEFAULT_OPS,
	.fb_mmap	= rockchip_fbdev_mmap,
	.fb_destroy	= rockchip_fbdev_destroy,
	__FB_DEFAULT_DMAMEM_OPS_RDWR,
	__FB_DEFAULT_DMAMEM_OPS_DRAW,
};

static int rockchip_drm_fbdev_create(struct drm_fb_helper *helper,
				     struct drm_fb_helper_surface_size *sizes)
{
	struct drm_mode_fb_cmd2 mode_cmd = { 0 };
	struct drm_device *dev = helper->dev;
	struct rockchip_gem_object *rk_obj;
	struct drm_framebuffer *fb;
	unsigned int bytes_per_pixel;
	unsigned long offset;
	struct fb_info *fbi;
	size_t size;

	bytes_per_pixel = DIV_ROUND_UP(sizes->surface_bpp, 8);

	mode_cmd.width = sizes->surface_width;
	mode_cmd.height = sizes->surface_height;
	mode_cmd.pitches[0] = sizes->surface_width * bytes_per_pixel;
	mode_cmd.pixel_format = drm_mode_legacy_fb_format(sizes->surface_bpp,
		sizes->surface_depth);

	size = mode_cmd.pitches[0] * mode_cmd.height;

	rk_obj = rockchip_gem_create_object(dev, size, true, 0);
	if (IS_ERR(rk_obj))
		return PTR_ERR(rk_obj);

	fb = rockchip_drm_framebuffer_init(dev, &mode_cmd, &rk_obj->base);
	if (IS_ERR(fb)) {
		drm_gem_object_put(&rk_obj->base);
		return PTR_ERR(fb);
	}

	fbi = drm_fb_helper_alloc_info(helper);
	if (IS_ERR(fbi)) {
		drm_framebuffer_put(fb);
		return PTR_ERR(fbi);
	}

	helper->fb = fb;
	fbi->fbops = &rockchip_drm_fbdev_ops;

	drm_fb_helper_fill_info(fbi, helper, sizes);

	offset = fbi->var.xoffset * bytes_per_pixel;
	offset += fbi->var.yoffset * fb->pitches[0];

	fbi->flags |= FBINFO_VIRTFB;
	fbi->screen_buffer = rk_obj->kvaddr + offset;
	fbi->screen_size = rk_obj->base.size;
	fbi->fix.smem_len = rk_obj->base.size;

	DRM_DEBUG_KMS("FB [%dx%d]-%d kvaddr=%p offset=%ld size=%zu\n",
		      fb->width, fb->height, fb->format->depth,
		      rk_obj->kvaddr,
		      offset, size);

	return 0;
}

static const struct drm_fb_helper_funcs rockchip_drm_fb_helper_funcs = {
	.fb_probe = rockchip_drm_fbdev_create,
};

static void rockchip_fbdev_unregister(struct drm_client_dev *client)
{
	struct drm_fb_helper *helper = drm_fb_helper_from_client(client);
	struct rockchip_drm_private *priv = client->dev->dev_private;
	struct drm_mode_set *modeset;

	/*
	 * DW HDMI tears down its embedded connector at component unbind.
	 * An open fb or mapping can keep the client alive past that point.
	 * Drop the display routes now, leaving the framebuffer mapped.
	 */
	mutex_lock(&client->modeset_mutex);
	drm_client_for_each_modeset(modeset, client) {
		while (modeset->num_connectors)
			drm_connector_put(modeset->connectors[--modeset->num_connectors]);
	}
	mutex_unlock(&client->modeset_mutex);

	priv->fbdev_helper = NULL;
	if (helper->info)
		drm_fb_helper_unregister_info(helper);
	else
		rockchip_fbdev_free(helper);
}

static int rockchip_fbdev_restore(struct drm_client_dev *client)
{
	return drm_fb_helper_restore_fbdev_mode_unlocked(drm_fb_helper_from_client(client));
}

static int rockchip_fbdev_hotplug(struct drm_client_dev *client)
{
	struct drm_fb_helper *helper = drm_fb_helper_from_client(client);
	int ret;

	if (client->dev->fb_helper && !helper->deferred_setup)
		return drm_fb_helper_hotplug_event(helper);

	if (!client->dev->fb_helper) {
		ret = drm_fb_helper_init(client->dev, helper);
		if (ret)
			return ret;
	}
	ret = drm_fb_helper_initial_config(helper);
	if (ret)
		rockchip_fbdev_fini(helper);
	return ret;
}

static const struct drm_client_funcs rockchip_fbdev_client_funcs = {
	.owner = THIS_MODULE,
	.unregister = rockchip_fbdev_unregister,
	.restore = rockchip_fbdev_restore,
	.hotplug = rockchip_fbdev_hotplug,
};

int rockchip_drm_fbdev_init(struct drm_device *dev)
{
	struct rockchip_drm_private *private = dev->dev_private;
	struct drm_fb_helper *helper;
	int ret;

	if (!dev->mode_config.num_crtc || !dev->mode_config.num_connector)
		return -EINVAL;

	helper = kzalloc(sizeof(*helper), GFP_KERNEL);
	if (!helper)
		return -ENOMEM;

	drm_fb_helper_prepare(dev, helper, PREFERRED_BPP, &rockchip_drm_fb_helper_funcs);
	ret = drm_client_init(dev, &helper->client, "fbdev", &rockchip_fbdev_client_funcs);
	if (ret)
		goto err_unprepare;
	private->fbdev_helper = helper;
	drm_client_register(&helper->client);
	return 0;

err_unprepare:
	drm_fb_helper_unprepare(helper);
	kfree(helper);
	return ret;
}
