ARCH:=aarch64
SUBTARGET:=zx279133
BOARDNAME:=ZX279133 based boards
CPU_TYPE:=cortex-a53
KERNELNAME:=Image dtbs

# ZX279133 SoC-wide default hardware acceleration & diagnostics packages:
# 1. NPPT NPU L2/L3/VLAN/PPPoE/NAT44/NAT66/4in6 flowtable hardware offload
# 2. Cross-family tunnel fastpath (DS-Lite/MAP-E/IPIP6, 6in4/6rd, IPIP, GRE, WG, VXLAN)
# 3. Unified NPU Smart SQM v5 + 32 MiB se-ddr (enabled
#    across SR1010 and PON ONUs via routers.mk/pon-onus.mk; experimental_sqm=0 default)
# 4. BTTL SEC + TRNG hardware crypto (24 algs: AES-GCM/RFC4106/CCM/CBC/CTR/ECB,
#    SM4/SM3, 3DES/DES, SHA1/224/256/384/512, MD5) & XFRM/IPsec ESP GRO offload
# 5. Userspace OpenSSL /dev/crypto + kTLS engine & benchmark utilities
# 6. Cortex-A53 multicore RPS/XPS steering & CPUFreq scaling
# 7. INET/INET6 sock_diag (inet/tcp/udp/raw_diag) for ss/proxy lookups and to
#    prevent kmodloader request_module("net-pf-16-proto-4-type-10") avalanches
DEFAULT_PACKAGES += \
	kmod-zte-npu \
	kmod-npu-tun \
	kmod-zte-fnoffload \
	zte-core \
	zte-client-limits \
	zte-wan-ports \
	kmod-nf-flow \
	kmod-nft-offload \
	kmod-nft-compat \
	kmod-ipt-core \
	kmod-ipt-conntrack \
	kmod-ipt-conntrack-extra \
	kmod-ipt-ipopt \
	kmod-ipt-ipset \
	kmod-nf-nat6 \
	kmod-ip6-tunnel \
	kmod-sit \
	kmod-ipip \
	kmod-gre \
	kmod-gre6 \
	kmod-wireguard \
	kmod-vxlan \
	ds-lite \
	6in4 \
	6rd \
	gre \
	wireguard-tools \
	luci-proto-ipv6 \
	luci-proto-wireguard \
	luci-proto-gre \
	ethtool \
	ip-full \
	kmod-inet-diag \
	kmod-ipsec \
	kmod-ipsec4 \
	kmod-ipsec6 \
	kmod-xfrm-interface \
	kmod-nft-xfrm \
	xfrm \
	luci-proto-xfrm \
	kmod-tls \
	kmod-dm \
	kmod-crypto-essiv \
	kmod-macsec \
	kmod-crypto-aead \
	kmod-crypto-authenc \
	kmod-crypto-cbc \
	kmod-crypto-ccm \
	kmod-crypto-cmac \
	kmod-crypto-ctr \
	kmod-crypto-des \
	kmod-crypto-ecb \
	kmod-crypto-echainiv \
	kmod-crypto-gcm \
	kmod-crypto-hmac \
	kmod-crypto-md5 \
	kmod-crypto-seqiv \
	kmod-crypto-sha1 \
	kmod-crypto-sha256 \
	kmod-crypto-sha512 \
	kmod-crypto-user \
	zx-sec-ctl \
	libopenssl-conf \
	libopenssl-devcrypto \
	openssl-util \
	autocore-arm \
	cpufreq \
	luci-app-cpufreq \
	luci-i18n-cpufreq-zh-cn

define Target/Description
	Build squashfs firmware and initramfs FIT images for the ZTE ZX279133 SoC family
	with NPPT NPU flowtable offload and BTTL SEC/TRNG hardware crypto acceleration enabled.
endef
