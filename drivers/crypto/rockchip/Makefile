# SPDX-License-Identifier: GPL-2.0-only

obj-$(CONFIG_CRYPTO_DEV_ROCKCHIP_CRYPTO) += rkcrypto/
obj-$(CONFIG_CRYPTO_DEV_ROCKCHIP_CE) += rkce/

obj-$(CONFIG_CRYPTO_DEV_ROCKCHIP_DEV) += cryptodev_linux/

obj-$(CONFIG_CRYPTO_DEV_RK3399_MAINLINE) += rk3399_crypto.o
rk3399_crypto-y := rk3288_crypto.o rk3288_crypto_skcipher.o rk3288_crypto_ahash.o
rk3399_crypto-$(CONFIG_CRYPTO_DEV_ROCKCHIP_TRNG) += rk3288_crypto_trng.o
