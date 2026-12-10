#
# OpenWrt package for pyubus (native libubus bindings for Python).
# Copy this directory into a feed (e.g. package/lang/python-pyubus). For a
# release, point PKG_SOURCE_VERSION at the tag and replace PKG_MIRROR_HASH
# with the value from `make package/python-pyubus/check FIXUP=1`.
# For local work: make package/python-pyubus/compile USE_SOURCE_DIR=/path/to/pyubus
#
# SPDX-License-Identifier: MIT
#

include $(TOPDIR)/rules.mk

PKG_NAME:=python-pyubus
PKG_VERSION:=2.1.0
PKG_RELEASE:=1

PKG_SOURCE_PROTO:=git
PKG_SOURCE_URL:=https://github.com/ArunEG/pyubus.git
PKG_SOURCE_VERSION:=v$(PKG_VERSION)
PKG_MIRROR_HASH:=a781bbdcc6778cdde1b4589ae2c6f5b77133f7cf0b0247a42c737b8365a359c9

PKG_LICENSE:=MIT
PKG_LICENSE_FILES:=LICENSE

PYTHON3_PKG_WHEEL_NAME:=pyubus

include $(INCLUDE_DIR)/package.mk
include $(TOPDIR)/feeds/packages/lang/python/python3-package.mk

define Package/python3-pyubus
  SECTION:=lang
  CATEGORY:=Languages
  SUBMENU:=Python
  TITLE:=Native libubus bindings for Python
  URL:=https://github.com/ArunEG/pyubus
  DEPENDS:=+python3-light +libubus +libubox
endef

define Package/python3-pyubus/description
  Python bindings for ubus that talk to ubusd through libubus directly:
  calls, events (listen/send) and published objects. Calls release the GIL,
  connections are thread-safe and reconnect after a ubusd restart. Also
  provides the python3-ubus module API (import pyubus as ubus).
endef

# The wheel's launcher embeds the host build python (an exec trampoline when the
# path is long), which FixShebang does not rewrite: install our own.
define Py3Package/python3-pyubus/install
	$(INSTALL_DIR) $(1)/usr/bin
	printf '#!/usr/bin/python3\nimport sys\nfrom pyubus.cli import main\nsys.exit(main())\n' > $(1)/usr/bin/pyubus
	chmod 0755 $(1)/usr/bin/pyubus
endef

$(eval $(call Py3Package,python3-pyubus))
$(eval $(call BuildPackage,python3-pyubus))
$(eval $(call BuildPackage,python3-pyubus-src))
