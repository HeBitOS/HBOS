CC = gcc
AS = nasm
LD = ld

BUILD_DIR ?= build
PDF_PYTHON ?= python3
# 源码分树。构建产物严格镜像源码树（$(SRC_GUI_DIR)/wm.c → build/gui/wm.o），
# 因此每加一个 SRC_* 变量，都要把对应的 .c/.asm 归到下面的源码列表里，
# 否则它不会被编译。
#   SRC_DIR             内核核心：启动后 C 代码、驱动、文件系统、网络、加密、
#                       内核侧头文件（sys/ types/ libc/）与工具命令
#   SRC_BOOT_DIR        启动期纯汇编（Long mode 入口、引导器 blob、SMP 引导）
#   SRC_APP_DIR         用户态应用框架：HAX SDK、注册式应用 ABI、旧式应用
#   SRC_GUI_DIR         GUI 子系统：桌面、合成器、窗口管理、Wayland、图形栈
#   SRC_USER_DIR        用户态：syscall ABI、libc、动态链接器、用户程序
SRC_DIR = src
SRC_BOOT_DIR = $(SRC_DIR)/boot
SRC_APP_DIR = $(SRC_DIR)/app
SRC_GUI_DIR = $(SRC_DIR)/gui
SRC_USER_DIR = $(SRC_DIR)/user
APP_DIR ?= app
HIVE_REPO ?= HIVE
# HAX 编译模块（HAX-Compile）：.hax 应用构建规则与 genhax.py 打包器。
# 子模块方式放在 HAX-Compile/，或作为兄弟目录 ../HAX-Compile。
HAX_COMPILE_DIR ?= $(if $(wildcard HAX-Compile/mk/hax-apps.mk),HAX-Compile,$(if $(wildcard ../HAX-Compile/mk/hax-apps.mk),../HAX-Compile,HAX-Compile))

# 可拆分构建开关：
#   HBOS_ENABLE_GUI=0   不链接桌面、窗口管理器和 GUI 内置应用
#   HBOS_BUNDLE_APPS=0  不链接注册式应用，并生成空 HAX 清单
HBOS_ENABLE_GUI ?= 1
HBOS_BUNDLE_APPS ?= 1
NOGUI_BUILD_DIR ?= build-nogui

# ── 版本命名规则 ────────────────────────────────────────────────
#   完整版本号:  v<MAJOR>.<MINOR>-beta<BETA>-pre<PRE>   例: v0.1-beta4-pre4
#     · MAJOR 大版本 / MINOR 中版本 — 里程碑号（当前 0.1，目标大版本 1.0）
#     · BETA  每次对外更新 +1
#     · PRE   内部小版本号（迭代构建）
#     · HIVE_GUI_REV 当前 HBOS beta 发布线上的 GUI 修订号
#   src/version.h 由下面这些值自动生成（仅在变化时重写），请勿手改 version.h。
#   设版本有三种方式：
#     · `make ver`  交互式询问并写入 version.mk（推荐）
#     · `make ask`  先询问版本再完整构建
#     · 命令行覆盖  make HBOS_VER_BETA=5
#   普通 `make` 不询问，沿用 version.mk（或下面的默认值），便于脚本/IDE 构建。
#   ISO 文件名: hbos-{bios|uefi}-v<...>_<YYYYMMDD>.iso
-include version.mk
HBOS_VER_MAJOR ?= 0
HBOS_VER_MINOR ?= 1
HBOS_VER_BETA  ?= 4
HBOS_VER_PRE   ?= 4
HIVE_GUI_REV   ?= 4

# 派生的各种格式
HBOS_VER_TAG_SUFFIX ?= release-deving
ifeq ($(HBOS_VER_PRE),0)
HBOS_VERSION     = v$(HBOS_VER_MAJOR).$(HBOS_VER_MINOR)-beta$(HBOS_VER_BETA)-$(HBOS_VER_TAG_SUFFIX)
HBOS_VERSION_REL = $(HBOS_VER_MAJOR).$(HBOS_VER_MINOR)-beta$(HBOS_VER_BETA)-$(HBOS_VER_TAG_SUFFIX)
HBOS_VERSION_STR = $(HBOS_VER_MAJOR).$(HBOS_VER_MINOR) beta$(HBOS_VER_BETA) $(HBOS_VER_TAG_SUFFIX)
HIVE_VERSION_REL = $(HBOS_VER_MAJOR).$(HBOS_VER_MINOR)-beta$(HBOS_VER_BETA)-$(HBOS_VER_TAG_SUFFIX)
else
HBOS_VERSION     = v$(HBOS_VER_MAJOR).$(HBOS_VER_MINOR)-beta$(HBOS_VER_BETA)-pre$(HBOS_VER_PRE)-gui.$(HIVE_GUI_REV)
HBOS_VERSION_REL = $(HBOS_VER_MAJOR).$(HBOS_VER_MINOR)-beta$(HBOS_VER_BETA)-pre$(HBOS_VER_PRE)-gui.$(HIVE_GUI_REV)
HBOS_VERSION_STR = $(HBOS_VER_MAJOR).$(HBOS_VER_MINOR) beta$(HBOS_VER_BETA) pre$(HBOS_VER_PRE) gui$(HIVE_GUI_REV)
HIVE_VERSION_REL = $(HBOS_VER_MAJOR).$(HBOS_VER_MINOR)-beta$(HBOS_VER_BETA)-pre$(HBOS_VER_PRE)-gui.$(HIVE_GUI_REV)
endif
HIVE_VERSION_TAG = HIVE $(HIVE_VERSION_REL)

# 默认目标仍为 all（下面的 version.h 规则在前，避免它抢占默认目标）
.DEFAULT_GOAL := all

# 交互式设置版本号 → version.mk（回车保留当前值）
.PHONY: ver ask apps
ver:
	@echo '── 设置 HBOS 构建版本号（直接回车保留当前值）──'; \
	 printf '  大版本 MAJOR [%s]: ' '$(HBOS_VER_MAJOR)'; read M; M=$${M:-$(HBOS_VER_MAJOR)}; \
	 printf '  中版本 MINOR [%s]: ' '$(HBOS_VER_MINOR)'; read N; N=$${N:-$(HBOS_VER_MINOR)}; \
	 printf '  beta  号  [%s]: ' '$(HBOS_VER_BETA)'; read B; B=$${B:-$(HBOS_VER_BETA)}; \
	 printf '  pre   号  [%s]: ' '$(HBOS_VER_PRE)'; read P; P=$${P:-$(HBOS_VER_PRE)}; \
	 printf '  GUI 修订号 [%s]: ' '$(HIVE_GUI_REV)'; read G; G=$${G:-$(HIVE_GUI_REV)}; \
	 printf 'HBOS_VER_MAJOR = %s\nHBOS_VER_MINOR = %s\nHBOS_VER_BETA = %s\nHBOS_VER_PRE = %s\nHIVE_GUI_REV = %s\n' \
	        "$$M" "$$N" "$$B" "$$P" "$$G" > version.mk; \
	 echo "✓ 已写入 version.mk:  v$$M.$$N-beta$$B-pre$$P / HIVE $$M.$$N-beta$$B-gui.$$G"

# 交互式选择要打包进镜像的 app/*.c（回车默认保留当前状态）。
# 选"不包含"时把源码移到 app/.disabled/（不是直接删除，可随时在下次
# make ask 时选择恢复）——效果和手动把 .c 从 app/ 删掉一样（genhax.py /
# HAX_APP_SRCS 都是 wildcard app/*.c，本来就不会看 app/.disabled/ 里的
# 东西），只是留了个反悔的余地。
apps:
	@mkdir -p app/.disabled; \
	 echo '── 选择要打包进镜像的 app（回车 = 保留当前状态）──'; \
	 for f in app/*.c; do \
	   [ -e "$$f" ] || continue; \
	   name=$$(basename "$$f" .c); \
	   printf '  包含 %-12s [Y/n]: ' "$$name"; read a; \
	   if [ "$$a" = "n" ] || [ "$$a" = "N" ]; then \
	     mv "$$f" "app/.disabled/$$name.c"; \
	     echo "    → 已移到 app/.disabled/（下次 make ask 可以选择恢复）"; \
	   fi; \
	 done; \
	 if ls app/.disabled/*.c >/dev/null 2>&1; then \
	   echo '── 已禁用的 app（回车 = 继续保持禁用）──'; \
	   for f in app/.disabled/*.c; do \
	     [ -e "$$f" ] || continue; \
	     name=$$(basename "$$f" .c); \
	     printf '  恢复 %-12s [y/N]: ' "$$name"; read a; \
	     if [ "$$a" = "y" ] || [ "$$a" = "Y" ]; then \
	       mv "$$f" "app/$$name.c"; \
	       echo "    → 已恢复到 app/"; \
	     fi; \
	   done; \
	 fi

# 先询问版本 + 要打包的 app，再完整构建（GUI + no-GUI 都打包）
ask: ver apps
	@$(MAKE) --no-print-directory all
	@$(MAKE) --no-print-directory nogui

# version.mk 缺失时不报错（占位规则）
version.mk: ;

# 由上面的版本变量自动生成 src/version.h（内容不变则不重写，避免无谓重编译）
.PHONY: version
version: $(SRC_DIR)/version.h
$(SRC_DIR)/version.h: Makefile version.mk
	@printf '%s\n' \
	  '#ifndef HBOS_VERSION_H' \
	  '#define HBOS_VERSION_H' \
	  '' \
	  '/* 本文件由 Makefile 的版本变量自动生成，请勿手改；改版本请编辑 Makefile。 */' \
	  '#define HBOS_VERSION     "$(HBOS_VERSION_STR)"' \
	  '#define HBOS_VERSION_REL "$(HBOS_VERSION_REL)"' \
	  '#define HBOS_VERSION_TAG "$(HBOS_VERSION)"' \
	  '#define HBOS_VERSION_NAME "HBOS - He Bit OS " HBOS_VERSION' \
	  '#define HIVE_VERSION_REL "$(HIVE_VERSION_REL)"' \
	  '#define HIVE_VERSION_TAG "$(HIVE_VERSION_TAG)"' \
	  '' \
	  '#endif /* HBOS_VERSION_H */' > $@.tmp
	@if cmp -s $@.tmp $@ 2>/dev/null; then rm -f $@.tmp; \
	 else mv $@.tmp $@; echo "✓ version.h → $(HBOS_VERSION)"; fi

# 引用 version.h 的目标显式依赖它，使版本变化时重新编译
$(BUILD_DIR)/kernel.o: $(SRC_DIR)/version.h
$(BUILD_DIR)/syscall.o: $(SRC_DIR)/version.h
$(BUILD_DIR)/tools/system.o: $(SRC_DIR)/version.h
$(BUILD_DIR)/shell/shell.o: $(SRC_DIR)/version.h
$(BUILD_DIR)/tools/gui.o: $(SRC_DIR)/version.h
$(BUILD_DIR)/gui/apps/app_settings.o: $(SRC_DIR)/version.h

KERNEL_BIOS = $(BUILD_DIR)/hbos-bios.bin
ISO_BIOS = $(BUILD_DIR)/hbos-bios.iso
ISO_UEFI = $(BUILD_DIR)/hbos-uefi.iso
ISO_HYBRID = $(BUILD_DIR)/hbos-hybrid.iso
UEFI_IMG = $(BUILD_DIR)/hbos_uefi.img
DISK_IMG = $(BUILD_DIR)/hbos_disk.img
INSTALL_IMG = $(BUILD_DIR)/hbos_installed.img
INSTALL_IMG_BIOS = $(BUILD_DIR)/hbos_installed_bios.img
INSTALL_IMG_UEFI = $(BUILD_DIR)/hbos_installed_uefi.img
VMWARE_BIOS_VMDK = $(BUILD_DIR)/hbos_vmware_bios.vmdk
VMWARE_UEFI_VMDK = $(BUILD_DIR)/hbos_vmware_uefi.vmdk
VBOX_BIOS_VDI = $(BUILD_DIR)/hbos_virtualbox_bios.vdi
VBOX_UEFI_VDI = $(BUILD_DIR)/hbos_virtualbox_uefi.vdi
LIMINE_EFI = limine-bin/bin/BOOTX64.EFI
UEFI_CD_IMG = $(BUILD_DIR)/limine_uefi_cd.img
OVMF_CODE ?= /usr/share/OVMF/OVMF_CODE_4M.fd
OVMF_VARS ?= /usr/share/OVMF/OVMF_VARS_4M.fd
QEMU_IMG ?= qemu-img

# ── 开机菜单等待时间（秒，GRUB 与 Limine 共用同一事实源） ──────────────
# 冷启动时间里唯一的大头：引导器自身加载只占几百毫秒，菜单倒计时才是白等。
# 原值 5 秒意味着每次启动都要先等 5 秒才把控制权交给内核；实测 BIOS ISO
# 因此从 1.7s 变成 7.1s（见 scripts/bench_boot.sh，差值≈4 秒的纯等待）。
# 菜单本身仍然显示、仍然可以按键选择，只是倒计时更短：
#   make BOOT_MENU_TIMEOUT=0   # 不等待；自动化/冒烟测试最快
#   make BOOT_MENU_TIMEOUT=5   # 旧行为：留足时间手动切 text fallback
BOOT_MENU_TIMEOUT ?= 1
# 生成文件按取值命名，于是改这个变量会自动重生成配置并重建 ISO/镜像，
# 无需 make clean。
GRUB_CFG = $(BUILD_DIR)/boot/grub-timeout-$(BOOT_MENU_TIMEOUT).cfg
LIMINE_CONF = $(BUILD_DIR)/boot/limine-timeout-$(BOOT_MENU_TIMEOUT).conf

CFLAGS = -m64 -ffreestanding -fno-stack-protector -fno-pic -fno-pie \
         -mcmodel=kernel -mno-red-zone -mno-80387 -mno-mmx -mno-sse -mno-sse2 \
         -O2 -Wall -Wextra -MMD -MP \
         -I$(SRC_DIR) -I$(SRC_DIR)/graphics -I$(SRC_DIR)/shell -I$(SRC_DIR)/core -I$(SRC_DIR)/tools -I$(SRC_GUI_DIR) -I$(SRC_USER_DIR) \
         -DHBOS_ENABLE_GUI=$(HBOS_ENABLE_GUI) -DHBOS_BUNDLE_APPS=$(HBOS_BUNDLE_APPS)

ASFLAGS = -f elf64 -DHBOS_BUILD_DIR='"$(BUILD_DIR)"'
LDFLAGS_BIOS = -m elf_x86_64 -static -Bsymbolic -nostdlib -T linker_bios.ld

QEMU = /usr/bin/qemu-system-x86_64
QEMU_ENV = env -u SNAP -u SNAP_NAME -u SNAP_REVISION -u SNAP_ARCH -u SNAP_INSTANCE_NAME \
           -u SNAP_COMMON -u SNAP_DATA -u SNAP_USER_COMMON -u SNAP_USER_DATA \
           -u SNAP_LIBRARY_PATH -u GTK_PATH -u GTK_EXE_PREFIX -u GIO_MODULE_DIR \
           -u GTK_IM_MODULE_FILE -u LOCPATH -u LD_LIBRARY_PATH -u LD_PRELOAD

# ── 用户素材（files/）──────────────────────────────────────────────
# 你放进 files/ 的任何东西，构建 release 产物时被原样打到镜像根下，
# 开机后在 HBOS 里是 /files/<原文件名>。这是"把素材带上，别去改源码"
# 的通道：壁纸、示例数据、待装软件包都走这里。
# 内容为空时不复制，也不会让 ISO 目标每次重打（用 stamp 记录最近一次
# 收集的内容指纹，files/ 变了才重建镜像）。
FILES_DIR ?= $(CURDIR)/files
FILES_PAYLOAD_STAMP = $(BUILD_DIR)/.files-stamp
# 目录说明文件不是用户素材，别打进镜像；.keep 只用来占住空目录。
FILES_TEXT_PATTERN = -name README.md -o -name .keep -o -name '.git*'
# 真正要打包的文件列表（排除说明文件）。留空 = 不复制任何东西。
# 必须在这里用 make 函数算好：写进 recipe 里的 $(...) 会被 make 当作变量
# 展开掉一轮，到 shell 里就成了空串，条件判断会永远为真。
# 用 wildcard 而不是 $(shell find)：wildcard 每次展开都重新求值，
# 而 $(shell) 在解析阶段只算一次、之后被缓存——那样新增文件后条件仍为假。
# 说明文件由 filter-out 排除（目录里的层级用 */* 覆盖到两级，够用且直观）。
FILES_PAYLOAD = $(filter-out %/README.md %/.keep,$(wildcard $(FILES_DIR)/* $(FILES_DIR)/*/*))
$(FILES_PAYLOAD_STAMP): $(FILES_PAYLOAD)
	@mkdir -p $(BUILD_DIR)
	@if [ -n "$(FILES_PAYLOAD)" ]; then \
	    sha256sum $(FILES_PAYLOAD) | sort > $@; \
	 else : > $@; fi

# 字体文件
FONT_TTF = fonts/ZhengGeDianHei-16.ttf
FONT_BIN = $(BUILD_DIR)/font_cjk.bin
# GUI proportional anti-aliased font (HarmonyOS Sans SC). Swap GUI_FONT_TTF to
# change the GUI typeface; glyph coverage is decided by tools/genfont.py.
GUI_FONT_TTF = fonts/HarmonyOS_Sans_SC_Regular.ttf
GUI_FONT_BIN = $(BUILD_DIR)/gui_font.bin
# 嵌入内核的压缩版（.incbin 的是它，不是上面这份原始数据）
GUI_FONT_PACKED = $(BUILD_DIR)/gui_font.pack
# Desktop wallpaper. Swap GUI_WALL_IMG to change it; genwall.py decodes/resizes.
GUI_WALL_IMG = photo/wallpaper.jpg
GUI_WALL_BIN = $(BUILD_DIR)/gui_wall.bin
GUI_WALL_PACKED = $(BUILD_DIR)/gui_wall.pack
# Flat anti-aliased GUI icons. Designs live in tools/genicon.py.
# Build-time customization: drop <name>.png (name = ICONS[] entry in
# tools/genicon.py) into $(GUI_ICON_OVERRIDE_DIR) to replace that tile; the
# HIVE desktop (launcher / taskbar / desktop shortcuts) picks it up
# automatically because it renders the embedded atlas by icon id.
GUI_ICON_BIN = $(BUILD_DIR)/gui_icons.bin
GUI_ICON_OVERRIDE_DIR = icon-overrides

# 注册式内建应用与 .hax 应用使用同一总开关。关闭时内核仍保留应用加载 ABI，
# 但不反向依赖任何具体应用实现。
ifeq ($(HBOS_BUNDLE_APPS),1)
APP_SRCS = $(wildcard $(SRC_APP_DIR)/legacy/*.c)
else
APP_SRCS =
endif

C_SRCS = \
	$(SRC_DIR)/kernel.c \
	$(SRC_DIR)/module.c \
	$(SRC_DIR)/hpt_policy.c \
	$(SRC_DIR)/smbios.c \
	$(SRC_DIR)/selftest.c \
	$(SRC_DIR)/acpi.c \
	$(SRC_DIR)/syscall.c \
	$(SRC_DIR)/linux_compat.c \
	$(SRC_DIR)/elf.c \
	$(SRC_DIR)/devfs.c \
	$(SRC_DIR)/rtc.c \
	$(SRC_DIR)/ipc.c \
	$(SRC_DIR)/pci.c \
	$(SRC_DIR)/net/net.c \
	$(SRC_DIR)/net/linux_stack.c \
	$(SRC_DIR)/net/linux_stack_module.c \
	$(SRC_DIR)/net_virtio.c \
	$(SRC_DIR)/net/nic_r8169.c \
	$(SRC_DIR)/tls.c \
	$(SRC_DIR)/block.c \
	$(SRC_DIR)/ahci.c \
	$(SRC_DIR)/nvme.c \
	$(SRC_DIR)/partition.c \
	$(SRC_DIR)/installer_core.c \
	$(SRC_DIR)/fs.c \
	$(SRC_DIR)/vfs.c \
	$(SRC_DIR)/boot_profile.c \
	$(SRC_DIR)/ata.c \
	$(SRC_DIR)/fb.c \
	$(SRC_DIR)/flanterm.c \
	$(SRC_DIR)/xhci.c \
	$(SRC_DIR)/usb_host.c \
	$(SRC_DIR)/usb_hid_parser.c \
	$(SRC_DIR)/usb_ehci.c \
	$(SRC_DIR)/usb_hid.c \
	$(SRC_DIR)/usb_msc.c \
	$(SRC_DIR)/smp.c \
	$(SRC_DIR)/ext2.c \
	$(SRC_DIR)/xfs.c \
	$(SRC_DIR)/fat32.c \
	$(SRC_DIR)/bmp.c \
	$(SRC_DIR)/inflate.c \
	$(SRC_DIR)/graphics/blob_unpack.c \
	$(SRC_DIR)/lib/json.c \
	$(SRC_DIR)/lib/utf8.c \
	$(SRC_DIR)/lib/crc32c.c \
	$(SRC_DIR)/lib/ext4_extent.c \
	$(SRC_DIR)/exfat.c \
	$(SRC_DIR)/ui/theme.c \
	$(SRC_DIR)/ui/ui_app.c \
	$(SRC_DIR)/ui/ui_alloc_kernel.c \
	$(SRC_DIR)/png.c \
	$(SRC_DIR)/jpeg.c \
	$(SRC_DIR)/wav.c \
	$(SRC_DIR)/ac97.c \
	$(SRC_DIR)/tty.c \
	$(SRC_DIR)/graphics/graphics.c \
	$(SRC_DIR)/graphics/fbdev.c \
	$(SRC_DIR)/graphics/font_cjk.c \
	$(SRC_DIR)/input/mouse.c \
	$(SRC_DIR)/input/linux_input.c \
	$(SRC_DIR)/shell/shell.c \
	$(SRC_DIR)/core/task.c \
	$(SRC_DIR)/core/sched_core.c \
	$(SRC_DIR)/lib/posix.c \
	$(SRC_DIR)/lib/string.c \
	$(SRC_DIR)/crypto/sha256.c \
	$(SRC_DIR)/crypto/x25519.c \
	$(SRC_DIR)/crypto/p256.c \
	$(SRC_DIR)/crypto/chacha20_poly1305.c \
	$(SRC_DIR)/crypto/aes_gcm.c \
	$(SRC_DIR)/tools/help.c \
	$(SRC_DIR)/tools/system.c \
	$(SRC_DIR)/tools/debug.c \
	$(SRC_DIR)/tools/history.c \
	$(SRC_DIR)/tools/file.c \
	$(SRC_DIR)/tools/app.c \
	$(SRC_DIR)/tools/ata.c \
	$(SRC_DIR)/tools/disk.c \
	$(SRC_DIR)/tools/installer.c \
	$(SRC_DIR)/tools/install_req.c \
	$(SRC_DIR)/tools/net.c \
	$(SRC_DIR)/tools/editor.c \
	$(SRC_DIR)/tools/cc.c \
	$(SRC_DIR)/tools/cppe.c \
	$(SRC_DIR)/tools/tcc_runtime_seed.c \
	$(SRC_DIR)/tools/theme_seed.c \
	$(SRC_DIR)/tools/distro_seed.c \
	$(SRC_DIR)/tools/hpt_repo_seed.c \
	$(SRC_DIR)/tools/web_vendor_seed.c \
	$(SRC_DIR)/tools/audio.c \
	$(SRC_DIR)/rtc_tz.c \
	$(APP_SRCS)

# 用户态运行时：应用加载 ABI、syscall 分发、动态链接器与 HAX 装载器。
# 它们和内核一起链接（同一 ELF），但只允许通过 ABI 边界互相调用。
USER_C_SRCS = \
	$(SRC_USER_DIR)/app_runtime.c \
	$(SRC_USER_DIR)/syscall.c \
	$(SRC_USER_DIR)/ldso.c \
	$(SRC_USER_DIR)/hax.c

C_SRCS += $(USER_C_SRCS)

# 桌面/GUI 是独立子系统：源码在 $(SRC_GUI_DIR)/，产物落 build/gui/。
# HBOS_ENABLE_GUI=0 时整棵子树换成 $(SRC_GUI_DIR)/nogui.c 一个空实现。
GUI_C_SRCS = \
	$(SRC_GUI_DIR)/gui_draw_impl.c \
	$(SRC_GUI_DIR)/gui_html.c \
	$(SRC_GUI_DIR)/gui_browser_layout.c \
	$(SRC_DIR)/ui/ui_widget.c \
	$(SRC_DIR)/ui/ui_controls.c \
	$(SRC_DIR)/gpu.c \
	$(SRC_DIR)/graphics/gui_font.c \
	$(SRC_DIR)/graphics/gui_wall.c \
	$(SRC_DIR)/graphics/gui_icons.c \
	$(SRC_DIR)/tools/gui.c \
	$(SRC_GUI_DIR)/service.c \
	$(SRC_GUI_DIR)/wm.c \
	$(SRC_GUI_DIR)/winsrv.c \
	$(SRC_GUI_DIR)/compositor.c \
	$(SRC_GUI_DIR)/effects.c \
	$(SRC_GUI_DIR)/gui_dirty.c \
	$(SRC_GUI_DIR)/gui_effects.c \
	$(SRC_GUI_DIR)/overview_layout.c \
	$(SRC_GUI_DIR)/wl/wl_surface.c \
	$(SRC_GUI_DIR)/wl/wl_compositor.c \
	$(SRC_GUI_DIR)/wl/wl_seat.c \
	$(SRC_GUI_DIR)/wayland/core/wl_wire.c \
	$(SRC_GUI_DIR)/wayland/core/wl_server.c \
	$(SRC_GUI_DIR)/wayland/iface/wl_iface_state.c \
	$(SRC_GUI_DIR)/wayland/iface/wl_iface_display.c \
	$(SRC_GUI_DIR)/wayland/iface/wl_iface_compositor.c \
	$(SRC_GUI_DIR)/wayland/iface/wl_iface_shm.c \
	$(SRC_GUI_DIR)/wayland/iface/wl_iface_seat.c \
	$(SRC_GUI_DIR)/wayland/iface/wl_iface_xdg.c \
	$(SRC_GUI_DIR)/wayland/backend/wl_backend_hive.c \
	$(SRC_GUI_DIR)/browser_backend.c \
	$(SRC_GUI_DIR)/browser_layout.c \
	$(SRC_GUI_DIR)/desktop_entry.c \
	$(SRC_GUI_DIR)/app_registry.c \
	$(SRC_GUI_DIR)/glass.c \
	$(SRC_GUI_DIR)/hiverc.c \
	$(SRC_GUI_DIR)/gui_apps.c \
	$(SRC_GUI_DIR)/apps/app_uigallery.c \
	$(SRC_GUI_DIR)/apps/app_browser.c \
	$(SRC_GUI_DIR)/apps/app_calc.c \
	$(SRC_GUI_DIR)/apps/app_clock.c \
	$(SRC_GUI_DIR)/apps/app_settings.c \
	$(SRC_GUI_DIR)/apps/app_files.c \
	$(SRC_GUI_DIR)/apps/app_taskmgr.c \
	$(SRC_GUI_DIR)/apps/app_shortcuts.c \
	$(SRC_GUI_DIR)/apps/app_imgview.c \
	$(SRC_GUI_DIR)/apps/app_hexview.c \
	$(SRC_GUI_DIR)/apps/app_snake.c \
	$(SRC_GUI_DIR)/apps/app_uwc.c \
	$(SRC_GUI_DIR)/apps/app_diag.c \
	$(SRC_GUI_DIR)/apps/app_notes.c \
	$(SRC_GUI_DIR)/apps/app_code.c \
	$(SRC_GUI_DIR)/apps/app_hpt.c \
	$(SRC_GUI_DIR)/apps/app_installer.c

C_SRCS += $(SRC_DIR)/drivers/virtio_gpu.c
ifeq ($(HBOS_ENABLE_GUI),1)
C_SRCS += $(GUI_C_SRCS)
else
C_SRCS += $(SRC_GUI_DIR)/nogui.c $(SRC_DIR)/drivers/virtio_gpu.c
endif

# 按子目录自动纳入新增源文件（无匹配时为空，安全）。
# 这样往 src/fs/ 或 src/i18n/ 里加新模块不必每加一个文件就改一次 Makefile。
C_SRCS += $(wildcard $(SRC_DIR)/fs/*.c) $(wildcard $(SRC_DIR)/i18n/*.c) \
          $(wildcard $(SRC_DIR)/graphics/drm/*.c)

C_OBJS = $(C_SRCS:$(SRC_DIR)/%.c=$(BUILD_DIR)/%.o)

# 内核核心的 CPU/内存/调度层（含启动期用的核心内存管理）
C_SRCS += \
	$(SRC_DIR)/core/gdt_idt.c \
	$(SRC_DIR)/core/pmm.c \
	$(SRC_DIR)/core/vmm.c \
	$(SRC_DIR)/core/heap.c

# 所有汇编源文件。启动期入口与 SMP 引导分别在 $(SRC_BOOT_DIR)/ 与 src/core/，
# 都随源码树落进 build/boot/ 与 build/core/。
ASM_SRCS = \
	$(SRC_BOOT_DIR)/boot.asm \
	$(SRC_BOOT_DIR)/grub_blob.asm \
	$(SRC_DIR)/core/task_switch.asm \
	$(SRC_DIR)/core/interrupt_asm.asm \
	$(SRC_DIR)/core/smp_trampoline.asm \
	$(SRC_DIR)/graphics/cjk_glyph.asm \
	$(SRC_USER_DIR)/tcc_runtime_blob.asm \
	$(SRC_USER_DIR)/tcc_headers_blob.asm \
	$(SRC_USER_DIR)/hpt_repo_blob.asm \
	$(SRC_USER_DIR)/web_vendor_blob.asm

C_SRCS += $(SRC_DIR)/drivers/virtio_gpu.c
ifeq ($(HBOS_ENABLE_GUI),1)
ASM_SRCS += \
	$(SRC_DIR)/graphics/gui_glyph.asm \
	$(SRC_DIR)/graphics/gui_wallimg.asm \
	$(SRC_DIR)/graphics/gui_iconsimg.asm
endif

ASM_OBJS = $(ASM_SRCS:$(SRC_DIR)/%.asm=$(BUILD_DIR)/%.o)

# ── HAX 应用：多结构模式自动编译并打包进内核 ─────────────────────────
# 编译规则模块（HAX-Compile 的 mk/hax-apps.mk，含 .hax 内嵌图标）在下方
# user-progs 之后 include——需要 USER_CFLAGS / USER_LDFLAGS / USER_LIBC_OBJS
# 等宿主变量已定义，规则前置条件才能正确展开。

include mk/secure_net.mk

# HAX 输出对象必须在 $(KERNEL_BIOS) 链接规则之前定义：规则前置条件在读取
# 时立即展开，靠后的递归定义来不及生效（其余 HAX 变量只被更后面的规则
# 引用，可以留在下方 include 处）。
HAX_BLOB     = $(BUILD_DIR)/hax_blob.bin
HAX_MANIFEST = $(BUILD_DIR)/hax_manifest.c
HAX_MODE_STAMP = $(BUILD_DIR)/.hax-mode-$(HBOS_COMPAT_SMOKE)-$(if $(strip $(HBOS_MUSL_SYSROOT)),musl,nomusl)-$(if $(strip $(HBOS_GLIBC_LIBDIR)),glibc,noglibc)
HAX_OBJS     = $(BUILD_DIR)/hax_manifest.o $(BUILD_DIR)/user/hax_blob.o

ALL_OBJS = $(C_OBJS) $(ASM_OBJS) $(HAX_OBJS) $(SECURE_NET_OBJS)

.PHONY: all clean run run-kde kde-image kde-img kde-img-check kde-accept vm mouse-test test-all run-bios run-iso run-bios-nodisk run-bios-disk run-bios-ahci install-img vmware-bios vmware-uefi vbox-bios vbox-uefi release smoke bench-boot xhci-smoke chromium-baseline browser-test crypto-test ext2-diff hbfs-batch-test inflate-bench ui-test hive-test hive-sync linux-compat-lib nogui nogui-bios nogui-uefi nogui-smoke fat32-smoke tcp-bulk-test run-nogui run-nogui-bios run-nogui-uefi core-only run-hdd run-hdd-bios run-hdd-uefi iso bios-iso uefi uefi-iso hybrid-iso uefi-img disk-img run-uefi run-iso-uefi run-uefi-nodisk run-uefi-headless run-uefi-disk run-uefi-ahci run-uefi-img limine-uefi help font user-progs user-progs-clean linux-compat-smoke deps test

# 全新 clone 的第一站：递归拉子模块（含 mbedtls 嵌套）+ 检查宿主机工具。
# 幂等，不发 sudo、不装包，缺包时只打印安装命令。
deps:
	bash scripts/fetch-deps.sh

all: iso

help:
	@echo "HBOS common targets:"
	@echo "  make            Build BIOS and UEFI ISOs"
	@echo "  make run        Boot BIOS hard disk image in QEMU"
	@echo "  make run-uefi   Boot UEFI hard disk image in QEMU"
	@echo "  make release    Build ISOs plus VMware/VirtualBox disk images"
	@echo "  make smoke      Build release and boot-test BIOS/UEFI ISO/HDD/VMDK"
	@echo "  make xhci-smoke Boot-test xHCI keyboard and mouse enumeration"
	@echo "  make chromium-baseline  Check module/API compatibility baseline"
	@echo "  make browser-test  Run browser backend capability-gate tests"
	@echo "  make deps       Check/complete submodules and host build dependencies"
	@echo "  make test       Run all host-side unit/differential tests"
	@echo "  make hive-test  Run HIVE widget event/layout unit tests"
	@echo "  make hive-sync  Export the transitional runtime/SDK mirror to HIVE_REPO"
	@echo "  make linux-compat-lib  Build opt-in Linux source compatibility library"
	@echo "  make nogui      Build BIOS/UEFI without desktop GUI or bundled apps"
	@echo "  make run-kde    Boot HBOS with KDE Plasma + Chromium ext2 disk image in QEMU"
	@echo "  make run-nogui  Build and boot the no-GUI BIOS ISO in QEMU"
	@echo "  make run-nogui-uefi  Build and boot the no-GUI UEFI ISO in QEMU"
	@echo "  make nogui-smoke  Boot-test no-GUI BIOS and UEFI ISOs"
	@echo "  make fat32-smoke  Regression-test FAT32 persistence (QEMU + host fsck/mtools)"
	@echo "  make tcp-bulk-test  Regression-test TCP bulk responses byte-for-byte (QEMU + host http.server)"
	@echo "  make core-only  Build HIVE-capable core without registered/HAX apps"
	@echo "  make clean      Clean build files"
	@echo ""
	@echo "Individual artifacts:"
	@echo "  make bios-iso       Build build/hbos-bios.iso"
	@echo "  make uefi-iso       Build build/hbos-uefi.iso"
	@echo "  make install-img    Build BIOS/UEFI bootable hard disk images"
	@echo "  make vmware-bios    Build VMware BIOS VMDK"
	@echo "  make vmware-uefi    Build VMware UEFI VMDK"
	@echo "  make vbox-bios      Build VirtualBox BIOS VDI"
	@echo "  make vbox-uefi      Build VirtualBox UEFI VDI"
	@echo "  make disk-img       Build blank HBFS data disk"
	@echo ""
	@echo "Debug boot targets:"
	@echo "  make run-iso        Boot BIOS ISO with persistent AHCI data disk"
	@echo "  make run-iso-uefi   Boot UEFI ISO with persistent AHCI data disk"
	@echo "  make run-bios-nodisk"
	@echo "  make run-uefi-nodisk"
	@echo "  make run-uefi-headless"

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR) $(BUILD_DIR)/graphics $(BUILD_DIR)/input $(BUILD_DIR)/shell $(BUILD_DIR)/core $(BUILD_DIR)/tools $(BUILD_DIR)/lib $(BUILD_DIR)/user $(BUILD_DIR)/apps $(BUILD_DIR)/gui $(BUILD_DIR)/crypto

# Font generation
font: $(FONT_BIN) $(GUI_FONT_BIN) $(GUI_WALL_BIN) $(GUI_ICON_BIN)

$(FONT_BIN): $(FONT_TTF) tools/genhzk.py
	@echo "[MAKE] Generating CJK font bitmap..."
	python3 tools/genhzk.py $(FONT_TTF) $(FONT_BIN)
	@echo "[MAKE] CJK font: $(FONT_BIN)"

$(GUI_FONT_BIN): $(GUI_FONT_TTF) tools/genfont.py
	@echo "[MAKE] Generating GUI proportional font atlas..."
	python3 tools/genfont.py $(GUI_FONT_TTF) $(GUI_FONT_BIN)
	@echo "[MAKE] GUI font: $(GUI_FONT_BIN)"

# 嵌入内核的是压缩版（见 tools/pack_blob.py 与 src/graphics/blob_unpack.c）：
# 字体 20 MB 是内核体积的最大单项，压到约 47% 后 ISO 明显变小。运行时由
# blob_unpack() 用 pmm_alloc_blocks 拿连续物理页解压回原样。
$(GUI_FONT_PACKED): $(GUI_FONT_BIN) tools/pack_blob.py
	@python3 tools/pack_blob.py $(GUI_FONT_BIN) $@

$(GUI_WALL_BIN): $(GUI_WALL_IMG) tools/genwall.py
	@echo "[MAKE] Generating desktop wallpaper..."
	python3 tools/genwall.py "$(GUI_WALL_IMG)" $(GUI_WALL_BIN)
	@echo "[MAKE] Wallpaper: $(GUI_WALL_BIN)"

$(GUI_WALL_PACKED): $(GUI_WALL_BIN) tools/pack_blob.py
	@python3 tools/pack_blob.py $(GUI_WALL_BIN) $@

$(GUI_ICON_BIN): tools/genicon.py $(wildcard $(GUI_ICON_OVERRIDE_DIR)/*.png)
	@echo "[MAKE] Generating flat GUI icons..."
	python3 tools/genicon.py --overrides "$(GUI_ICON_OVERRIDE_DIR)" $(GUI_ICON_BIN)
	@echo "[MAKE] Icons: $(GUI_ICON_BIN)"

# NASM (.asm) — various directories
# 启动期汇编在 $(SRC_BOOT_DIR)/ 下，产物落在 build/boot/；SMP 引导与核心切换在
# src/core/，由 core/%.o 通配规则接管。boot_efi.asm 已迁入 $(SRC_BOOT_DIR)/ 但暂不
# 参与构建（UEFI 走 Limine），日后启用时给 ASM_SRCS 加一行即可。
$(BUILD_DIR)/boot/%.o: $(SRC_BOOT_DIR)/%.asm | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(AS) $(ASFLAGS) $< -o $@

$(BUILD_DIR)/core/%.o: $(SRC_DIR)/core/%.asm | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(AS) $(ASFLAGS) $< -o $@

$(BUILD_DIR)/graphics/%.o: $(SRC_DIR)/graphics/%.asm | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(AS) $(ASFLAGS) $< -o $@

# The incbin objects must REASSEMBLE when their embedded blob changes — a normal
# (not order-only) prerequisite, otherwise a regenerated blob is silently stale.
$(BUILD_DIR)/graphics/cjk_glyph.o: $(FONT_BIN)
$(BUILD_DIR)/graphics/gui_glyph.o: $(GUI_FONT_PACKED)
$(BUILD_DIR)/graphics/gui_wallimg.o: $(GUI_WALL_PACKED)
$(BUILD_DIR)/graphics/gui_iconsimg.o: $(GUI_ICON_BIN)

# ── GRUB BIOS 引导块（供 guest 内 install 写出可引导盘）─────────────
# 用户要求 BIOS 用 GRUB（UEFI 用 Limine）。让 `install auto` 产出的盘能
# 独立引导，需要 MBR 引导代码（boot.img 前 446B）与 core.img（LBA1 起）。
# 内核里没有 ISO9660/ATAPI，拿不到 CD 上的引导文件，所以构建期生成后经
# $(SRC_BOOT_DIR)/grub_blob.asm 的 incbin 嵌入内核。
#
# core.img 内嵌一段最小 config：它只负责找到 FAT 分区上的 grub.cfg 并
# configfile 过去，真正的菜单留给盘上的 /boot/grub/grub.cfg（可由 install
# 写出，便于版本升级而不必重刷 core.img）。
GRUB_BLOB_DIR   = $(BUILD_DIR)/grub
GRUB_BOOT_IMG   = $(GRUB_BLOB_DIR)/boot.img
GRUB_CORE_IMG   = $(GRUB_BLOB_DIR)/core.img
GRUB_EMBED_CFG  = $(GRUB_BLOB_DIR)/embedded.cfg
GRUB_MKIMAGE_MODULES = biosdisk part_msdos part_gpt fat ext2 xfs normal multiboot2 search search_fs_file configfile

$(GRUB_EMBED_CFG): | $(BUILD_DIR)
	@mkdir -p $(@D)
	@printf 'set timeout=1\nset default=0\nsearch --no-floppy --set=root --file /boot/hbos.bin\nset prefix=($$root)/boot/grub\nconfigfile /boot/grub/grub.cfg\n' > $@

$(GRUB_BOOT_IMG): /usr/lib/grub/i386-pc/boot.img | $(BUILD_DIR)
	@mkdir -p $(@D)
	@cp $< $@

$(GRUB_CORE_IMG): $(GRUB_EMBED_CFG) Makefile | $(BUILD_DIR)
	@mkdir -p $(@D)
	grub-mkimage -O i386-pc -o $@ -p /boot/grub -c $(GRUB_EMBED_CFG) $(GRUB_MKIMAGE_MODULES)
	@echo "✓ GRUB core.img: $@ ($$(stat -c %s $@) bytes)"

# blob 变化必须重新汇编（普通先决条件，非 order-only）
$(BUILD_DIR)/boot/grub_blob.o: $(SRC_DIR)/boot/grub_blob.asm $(GRUB_BOOT_IMG) $(GRUB_CORE_IMG) | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(AS) $(ASFLAGS) $< -o $@

$(BUILD_DIR)/user/tcc_runtime_blob.o: $(SRC_USER_DIR)/tcc_runtime_blob.asm $(BUILD_DIR)/tcc/hbos_runtime.o | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(AS) $(ASFLAGS) $< -o $@

# TCC sysinclude header bundle (tools/genheaders.py, seeded into ramfs at
# boot by src/tools/tcc_runtime_seed.c) — lets `#include <stdio.h>` etc.
# resolve in TCC-compiled user programs; see $(SRC_USER_DIR)/tcc_headers_blob.asm.
$(BUILD_DIR)/tcc/headers.bin: tools/genheaders.py $(wildcard $(SRC_USER_DIR)/libc/*.h) $(wildcard $(SRC_USER_DIR)/libc/sys/*.h) $(wildcard $(TCC_DIR)/include/*.h) | $(BUILD_DIR)
	@mkdir -p $(@D)
	python3 tools/genheaders.py $(SRC_USER_DIR)/libc $(TCC_DIR)/include $@

$(BUILD_DIR)/user/tcc_headers_blob.o: $(SRC_USER_DIR)/tcc_headers_blob.asm $(BUILD_DIR)/tcc/headers.bin | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(AS) $(ASFLAGS) $< -o $@

# ── 内置 web vendor 包（Vue 运行时等）───────────────────────────────
# third_party/web-vendor/ 里的文件打成 blob 经 web_vendor_blob.asm incbin 嵌入
# 内核，开机由 src/tools/web_vendor_seed.c 解包到 ramfs /system，让浏览器管线
# 不依赖网络也能拿到 Vue 2 window.Vue（外链 Vue 抓取失败时兜底）。
WEB_VENDOR_BIN = $(BUILD_DIR)/web-vendor.bin

$(WEB_VENDOR_BIN): tools/genwebblob.py $(wildcard third_party/web-vendor/*)
	python3 tools/genwebblob.py third_party/web-vendor $@

$(BUILD_DIR)/user/web_vendor_blob.o: $(SRC_USER_DIR)/web_vendor_blob.asm $(WEB_VENDOR_BIN) | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(AS) $(ASFLAGS) $< -o $@

# C rules — one generic rule for all subdirectories
$(BUILD_DIR)/%.o: $(SRC_DIR)/%.c | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -c $(CFLAGS) $< -o $@

$(BUILD_DIR)/graphics/%.o: $(SRC_DIR)/graphics/%.c | $(BUILD_DIR) $(FONT_BIN)
	@mkdir -p $(@D)
	$(CC) -c $(CFLAGS) $< -o $@

$(BUILD_DIR)/shell/%.o: $(SRC_DIR)/shell/%.c | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -c $(CFLAGS) $< -o $@

$(BUILD_DIR)/input/%.o: $(SRC_DIR)/input/%.c | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -c $(CFLAGS) $< -o $@

$(BUILD_DIR)/gui/%.o: $(SRC_GUI_DIR)/%.c | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -c $(CFLAGS) $< -o $@

$(BUILD_DIR)/core/%.o: $(SRC_DIR)/core/%.c | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -c $(CFLAGS) $< -o $@

$(BUILD_DIR)/tools/%.o: $(SRC_DIR)/tools/%.c | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -c $(CFLAGS) $< -o $@

$(BUILD_DIR)/lib/%.o: $(SRC_DIR)/lib/%.c | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -c $(CFLAGS) $< -o $@

$(BUILD_DIR)/i18n/%.o: $(SRC_DIR)/i18n/%.c | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -c $(CFLAGS) $< -o $@

$(BUILD_DIR)/user/%.o: $(SRC_USER_DIR)/%.c | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -c $(CFLAGS) $< -o $@

$(BUILD_DIR)/apps/%.o: $(SRC_APP_DIR)/legacy/%.c | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -c $(CFLAGS) $< -o $@

# Link
$(KERNEL_BIOS): $(ALL_OBJS) linker_bios.ld
	$(LD) $(LDFLAGS_BIOS) $(filter-out linker_bios.ld,$^) -o $@
	@echo "✓ BIOS kernel: $@"

# ── 引导配置生成（GRUB / Limine） ──────────────────────────────────────
# 两份配置的内容只随 BOOT_MENU_TIMEOUT 变化；生成物按取值命名，因此改这个
# 变量会让下面的 ISO/镜像规则自然重跑（依赖文件换了名字），不必 make clean。
$(GRUB_CFG): Makefile
	@mkdir -p $(dir $@)
	@printf 'set timeout=$(BOOT_MENU_TIMEOUT)\nset default=0\ninsmod all_video\ninsmod gfxterm\nset gfxmode=auto,2560x1600x32,2560x1440x32,1920x1200x32,1920x1080x32,1680x1050x32,1600x900x32,1440x900x32,1366x768x32,1280x800x32,1024x768x32\n' > $@
	@printf 'menuentry "HBOS $(HBOS_VERSION) (graphics auto)" {\n  terminal_output gfxterm\n  set gfxpayload=keep\n  multiboot2 /boot/hbos.bin\n  module2 /boot/hbos.bin hbos-kernel\n}\n' >> $@
	@printf 'menuentry "HBOS $(HBOS_VERSION) (text fallback)" {\n  terminal_output console\n  set gfxpayload=text\n  multiboot2 /boot/hbos.bin\n  module2 /boot/hbos.bin hbos-kernel\n}\n' >> $@

# Limine 配置以仓库里的 limine.conf 为模板，只把 TIMEOUT 行替换成当前取值，
# 其余内容（协议、内核路径、分辨率）保持原样。
$(LIMINE_CONF): limine.conf Makefile
	@mkdir -p $(dir $@)
	@sed -e 's/^\(TIMEOUT[[:space:]]*:[[:space:]]*\).*/\1$(BOOT_MENU_TIMEOUT)/' limine.conf > $@

$(ISO_BIOS): $(KERNEL_BIOS) $(GRUB_CFG) $(FILES_PAYLOAD_STAMP)
	@rm -rf $(BUILD_DIR)/isodir-bios
	@mkdir -p $(BUILD_DIR)/isodir-bios/boot/grub
	@cp $(KERNEL_BIOS) $(BUILD_DIR)/isodir-bios/boot/hbos.bin
	@cp $(GRUB_CFG) $(BUILD_DIR)/isodir-bios/boot/grub/grub.cfg
	@if [ -n "$(ISO_PAYLOAD)" ]; then cp -a "$(ISO_PAYLOAD)" $(BUILD_DIR)/isodir-bios/payload; fi
	@if [ -n "$(FILES_PAYLOAD)" ]; then \
	    cp -a $(FILES_DIR) $(BUILD_DIR)/isodir-bios/files; \
	    echo "✓ 已打包 $(FILES_DIR)/ → ISO:/files"; \
	 fi
	@grub-mkrescue -o $@ $(BUILD_DIR)/isodir-bios
	@cp $@ "$(BUILD_DIR)/hbos-bios-$(HBOS_VERSION)_$(shell date +%Y%m%d).iso"
	@echo "✓ BIOS ISO: $@"
	@echo "✓ Versioned BIOS ISO: $(BUILD_DIR)/hbos-bios-$(HBOS_VERSION)_$(shell date +%Y%m%d).iso"

$(ISO_UEFI): $(KERNEL_BIOS) $(LIMINE_EFI) $(UEFI_CD_IMG) $(LIMINE_CONF) $(FILES_PAYLOAD_STAMP)
	@rm -rf $(BUILD_DIR)/isodir-uefi
	@mkdir -p $(BUILD_DIR)/isodir-uefi/EFI/BOOT $(BUILD_DIR)/isodir-uefi/boot
	@cp $(KERNEL_BIOS) $(BUILD_DIR)/isodir-uefi/boot/hbos.bin
	@cp $(LIMINE_CONF) $(BUILD_DIR)/isodir-uefi/limine.conf
	@cp $(LIMINE_EFI) $(BUILD_DIR)/isodir-uefi/EFI/BOOT/BOOTX64.EFI
	@cp $(UEFI_CD_IMG) $(BUILD_DIR)/isodir-uefi/boot/uefi-cd.img
	@if [ -n "$(FILES_PAYLOAD)" ]; then \
	    cp -a $(FILES_DIR) $(BUILD_DIR)/isodir-uefi/files; \
	 fi
	@xorriso -as mkisofs -R -r -J -V HBOS_UEFI \
		-eltorito-alt-boot -e boot/uefi-cd.img -no-emul-boot \
		-efi-boot-part --efi-boot-image --protective-msdos-label \
		-o $@ $(BUILD_DIR)/isodir-uefi >/dev/null 2>&1
	@cp $@ "$(BUILD_DIR)/hbos-uefi-$(HBOS_VERSION)_$(shell date +%Y%m%d).iso"
	@echo "✓ UEFI ISO: $@"
	@echo "✓ Versioned UEFI ISO: $(BUILD_DIR)/hbos-uefi-$(HBOS_VERSION)_$(shell date +%Y%m%d).iso"

$(ISO_HYBRID): $(KERNEL_BIOS) $(LIMINE_EFI) $(UEFI_CD_IMG) $(LIMINE_CONF) limine-bin/bin/limine-bios.sys limine-bin/bin/limine-bios-cd.bin limine-bin/bin/limine $(FILES_PAYLOAD_STAMP)
	@rm -rf $(BUILD_DIR)/isodir-hybrid
	@mkdir -p $(BUILD_DIR)/isodir-hybrid/EFI/BOOT $(BUILD_DIR)/isodir-hybrid/boot
	@cp $(KERNEL_BIOS) $(BUILD_DIR)/isodir-hybrid/boot/hbos.bin
	@cp $(LIMINE_CONF) $(BUILD_DIR)/isodir-hybrid/limine.conf
	@cp limine-bin/bin/limine-bios.sys $(BUILD_DIR)/isodir-hybrid/boot/limine-bios.sys
	@cp limine-bin/bin/limine-bios-cd.bin $(BUILD_DIR)/isodir-hybrid/boot/limine-bios-cd.bin
	@cp $(UEFI_CD_IMG) $(BUILD_DIR)/isodir-hybrid/boot/uefi-cd.img
	@cp $(LIMINE_EFI) $(BUILD_DIR)/isodir-hybrid/EFI/BOOT/BOOTX64.EFI
	@if [ -n "$(FILES_PAYLOAD)" ]; then \
	    cp -a $(FILES_DIR) $(BUILD_DIR)/isodir-hybrid/files; \
	 fi
	@xorriso -as mkisofs -R -r -J -V HBOS_HYBRID \
		-b boot/limine-bios-cd.bin -no-emul-boot -boot-load-size 4 -boot-info-table \
		-eltorito-alt-boot -e boot/uefi-cd.img -no-emul-boot \
		-efi-boot-part --efi-boot-image --protective-msdos-label \
		-o $@ $(BUILD_DIR)/isodir-hybrid >/dev/null 2>&1
	@./limine-bin/bin/limine bios-install $@ >/dev/null 2>&1
	@cp $@ "$(BUILD_DIR)/hbos-hybrid-$(HBOS_VERSION)_$(shell date +%Y%m%d).iso"
	@echo "✓ Hybrid BIOS+UEFI ISO: $@"
	@echo "✓ Versioned Hybrid ISO: $(BUILD_DIR)/hbos-hybrid-$(HBOS_VERSION)_$(shell date +%Y%m%d).iso"

iso: $(ISO_BIOS) $(ISO_UEFI) $(ISO_HYBRID)

bios-iso: $(ISO_BIOS)

uefi-iso: $(ISO_UEFI)

hybrid-iso: $(ISO_HYBRID)

# ── 应用安装 / 镜像读写（宿主机侧） ─────────────────────────────
# make install-app APP_DEB=./x.deb      把 deb 装进镜像并开 QEMU 看效果
# make img-ls  P=/opt/x                列镜像里的目录
# make img-get P=/opt/x/f -o? O=/tmp/f 从镜像取文件
# make img-put F=./f D=/opt/x/f        往镜像写文件
APP_DEB ?= $(firstword $(wildcard $(CURDIR)/*.deb))
APP_IMG ?= $(BUILD_DIR)/c3-chromium.img
install-app: $(ISO_BIOS)
	@test -n "$(APP_DEB)" || { echo "用法: make install-app APP_DEB=./x.deb"; exit 1; }
	@python3 scripts/install_app.py --deb "$(APP_DEB)" --img "$(APP_IMG)" --iso $(ISO_BIOS)
img-ls:
	@python3 scripts/install_app.py --img "$(APP_IMG)" --img-ls "$(P)"
img-get:
	@python3 scripts/install_app.py --img "$(APP_IMG)" --img-get "$(P)" -o "$(O)"
img-put:
	@python3 scripts/install_app.py --img "$(APP_IMG)" --img-put "$(F)" --img-dest "$(D)"

# 桌面镜像 vs 无桌面镜像：
#
# 带 HIVE 桌面的镜像需要 HIVE/ 仓库在位（hive-sync 会往里导出运行时与 SDK）。
# 没有那个目录时，`make run` 自动退化成 `make run-nogui` —— no-GUI 构建
# 不引用 HIVE/ 下任何文件，所以只拿这一份源码也能直接跑起来。
ifeq ($(wildcard $(HIVE_REPO)/.),)
HBOS_NO_HIVE := 1
run:
	@echo "· 未找到 $(HIVE_REPO)/ —— 按 no-GUI 模式启动（等同 make run-nogui）"
	@$(MAKE) --no-print-directory run-nogui
else
run: run-hdd-bios
endif

# Wayland **协议层**回归：编译 → 装进镜像 → QEMU 里跑两个用例。
# （宿主侧 surface/seat 单测是上面的 wl-test，不要混淆。）
#
# 合成一条命令是有原因的：测试程序的源文件名带 linux_ 前缀，客机里
# 装的却是 /bin/wayland_*，两边靠人工对应时错过一次 —— 结果连着跑了几
# 轮的都是旧二进制，还把锅甩给了栈对齐和文件系统。现在编译输出名和
# 安装目标名都由 build_wl_tests.sh 的映射表统一给出。
WL_TEST_CASES = wayland_client wayland_surface
wl-proto-test: $(ISO_BIOS)
	@sh scripts/build_wl_tests.sh
	@for t in $(WL_TEST_CASES); do \
		echo "  install /bin/$$t"; \
		python3 scripts/install_app.py --img-put build/tests/$$t \
			--img-dest /bin/$$t >/dev/null; \
	done
	TMPDIR=$(BUILD_DIR)/tmp python3 scripts/qemu_session.py \
		$(ISO_BIOS) --disk $(APP_IMG) --mem 2048 \
		--boot-timeout 60 --timeout 50 \
		--log $(BUILD_DIR)/tmp/wl-proto-test.log \
		-- "wayland --probe-input" \
		   "run /bin/wayland_client" \
		   "run /bin/wayland_surface"
	@grep -E "wayland-test:|wl-surface:" $(BUILD_DIR)/tmp/wl-proto-test.log || true

vm: run

run-bios: run

run-iso: run-bios-ahci

run-bios-nodisk: $(ISO_BIOS)
	$(QEMU_ENV) $(QEMU) -cdrom $(ISO_BIOS) -m 512M -boot d -serial stdio -vga std -monitor none

disk-img: $(DISK_IMG)

$(INSTALL_IMG_BIOS): $(KERNEL_BIOS) $(LIMINE_EFI) $(LIMINE_CONF) tools/mkhbosdisk.py
	python3 tools/mkhbosdisk.py $@ --mode bios --kernel $(KERNEL_BIOS) --limine-conf $(LIMINE_CONF) --limine-dir limine-bin/bin

$(INSTALL_IMG_UEFI): $(KERNEL_BIOS) $(LIMINE_EFI) $(LIMINE_CONF) tools/mkhbosdisk.py
	python3 tools/mkhbosdisk.py $@ --mode uefi --kernel $(KERNEL_BIOS) --limine-conf $(LIMINE_CONF) --limine-dir limine-bin/bin

$(INSTALL_IMG): $(INSTALL_IMG_UEFI)
	@cp $(INSTALL_IMG_UEFI) $@

install-img: $(INSTALL_IMG_BIOS) $(INSTALL_IMG_UEFI) $(INSTALL_IMG)

$(VMWARE_BIOS_VMDK): $(INSTALL_IMG_BIOS)
	@rm -f $@
	$(QEMU_IMG) convert -f raw -O vmdk -o adapter_type=ide,subformat=monolithicSparse $(INSTALL_IMG_BIOS) $@
	@echo "✓ VMware BIOS VMDK: $@"

$(VMWARE_UEFI_VMDK): $(INSTALL_IMG_UEFI)
	@rm -f $@
	$(QEMU_IMG) convert -f raw -O vmdk -o adapter_type=ide,subformat=monolithicSparse $(INSTALL_IMG_UEFI) $@
	@echo "✓ VMware UEFI VMDK: $@"

$(VBOX_BIOS_VDI): $(INSTALL_IMG_BIOS)
	@rm -f $@
	$(QEMU_IMG) convert -f raw -O vdi $(INSTALL_IMG_BIOS) $@
	@echo "✓ VirtualBox BIOS VDI: $@"

$(VBOX_UEFI_VDI): $(INSTALL_IMG_UEFI)
	@rm -f $@
	$(QEMU_IMG) convert -f raw -O vdi $(INSTALL_IMG_UEFI) $@
	@echo "✓ VirtualBox UEFI VDI: $@"

vmware-bios: $(VMWARE_BIOS_VMDK)

vmware-uefi: $(VMWARE_UEFI_VMDK)

vbox-bios: $(VBOX_BIOS_VDI)

vbox-uefi: $(VBOX_UEFI_VDI)

release: $(ISO_BIOS) $(ISO_UEFI) $(VMWARE_BIOS_VMDK) $(VMWARE_UEFI_VMDK) $(VBOX_BIOS_VDI) $(VBOX_UEFI_VDI)
	@echo "✓ Release artifacts:"
	@echo "  $(ISO_BIOS)"
	@echo "  $(ISO_UEFI)"
	@echo "  $(VMWARE_BIOS_VMDK)"
	@echo "  $(VMWARE_UEFI_VMDK)"
	@echo "  $(VBOX_BIOS_VDI)"
	@echo "  $(VBOX_UEFI_VDI)"

smoke:
	bash scripts/smoke.sh

# 冷启动时间基准：分别测引导器阶段（固件+引导器+加载内核）与内核阶段，
# 输出每次运行与中位数。RUNS/ONLY 可覆盖，例如：
#   make bench-boot RUNS=5
#   make bench-boot ONLY=bios
bench-boot: $(ISO_BIOS) $(ISO_UEFI)
	RUNS=$(RUNS) ONLY=$(ONLY) bash scripts/bench_boot.sh

linux-compat-smoke: $(ISO_BIOS)
	bash scripts/test_linux_compat_smoke.sh $(ISO_BIOS)

xhci-smoke: $(ISO_BIOS)
	python3 scripts/test_usb_input.py
	python3 scripts/test_usb_disk.py

chromium-baseline:
	bash scripts/check_chromium_baseline.sh

# HBFS 批量扇区读写的等价性 + 底层命令数（首尾单扇区、中间整段合并）。
hbfs-batch-test: | $(BUILD_DIR)
	$(CC) -O2 -Wall -Wextra tests/host/test_hbfs_batch.c -o $(BUILD_DIR)/test_hbfs_batch
	$(BUILD_DIR)/test_hbfs_batch

# ChaCha20-Poly1305 的 RFC 8439 标准向量回归（真值来自规范，不是本仓库实现）。
crypto-test: | $(BUILD_DIR)
	$(CC) -O2 -Wall -Wextra -Isrc -include tests/host/hbos_shim.h \
		tests/host/test_chacha_poly.c src/crypto/chacha20_poly1305.c \
		tests/host/hbos_string_wrap.c -o $(BUILD_DIR)/test_chacha_poly
	$(BUILD_DIR)/test_chacha_poly

# ext2 宿主差分回归：真实镜像（mkfs.ext2 + debugfs）+ 块设备文件替身，
# 逐字节比对读回内容并打印底层块命令数（间接块缓存等优化的量化证据）。
ext2-diff:
	bash scripts/test_ext2_diff.sh

# inflate 解压的逐字节差分 + 吞吐量基准。
# 真值由宿主 Python zlib 生成（独立实现，见 tests/host/gen_inflate_vectors.py），
# 因此这个目标同时是"正确性差分"和"性能基准"：改动 inflate 后必须两边都过。
inflate-bench: | $(BUILD_DIR)
	python3 tests/host/gen_inflate_vectors.py $(BUILD_DIR)/inflate_vectors.h
	$(CC) -O2 -Wall -Wextra -Isrc -I$(BUILD_DIR) -include tests/host/hbos_shim.h \
		tests/host/test_inflate_diff.c src/inflate.c tests/host/hbos_string_wrap.c \
		-o $(BUILD_DIR)/test_inflate
	$(BUILD_DIR)/test_inflate

# 主题层与 JSON 解析器的宿主单测，外加"禁止硬编码颜色"的静态断言。
# 为什么放宿主：主题文件必须能安全降级（损坏/缺键/非法色都不能让系统起不来），
# 这类负例在 QEMU 里难以构造和观察。这里穷举畸形输入，秒级回归，不必启动虚拟机。
# .desktop 解析/生成：安装器与启动器的共同契约，纯字符串逻辑，宿主直编
de-test: | $(BUILD_DIR)
	$(CC) -O2 -Wall -Wextra -Werror -Isrc \
		$(SRC_GUI_DIR)/desktop_entry.c tests/host/test_desktop_entry.c \
		-o $(BUILD_DIR)/test_desktop_entry
	$(BUILD_DIR)/test_desktop_entry

# 头文件注释模板与索引的静态检查（docs/wiki/CODE_STYLE.md §3.1）。
# 纯文本扫描，不需要编译，秒级返回；放在 ui-test 之前跑，改头文件时先挡住
# "索引和正文不一致"这种文档撒谎。故意不塞进 `make all`：它当前对存量头文件
# 全量报错，等逐目录补齐后再接进默认构建。
.PHONY: check-headers
check-headers:
	@bash scripts/check_headers.sh

# 生成 compile_commands.json，给编辑器（clangd / VSCode C/C++ / CLion）提供
# 每个文件真实的编译环境，从而支持「跳转到定义」「找引用」「补全」。
#
# 什么时候该重跑：新增 .c/.h、改了 CFLAGS、改了 mk/secure_net.mk 的 include
# 路径。日常改函数体不用重跑（参数没变）。
#
# 注意：不要改成"生成一个 include 所有头文件的汇总头"。内核与用户态的同名
# 头（string.h/errno.h/stat.h …16 组）函数签名不同——内核 memcpy 用
# uint64_t n、libc 用 size_t n——这是内核/用户态分离的设计，塞进同一个翻译
# 单元必然 redefinition。编辑器要的是"每个文件各自的真实环境"。
.PHONY: compile-db
compile-db:
	@python3 scripts/gen_compile_db.py

# 生成 src/hbos_all.h —— 聚合全部 179 个头文件的索引头，给编辑器用。
# 单文件浏览：打开它就能搜到 HBOS 的全部导出符号，Ctrl+Click 跳过去。
.PHONY: all-headers
all-headers:
	@python3 scripts/gen_all_headers.py

# 校验聚合头三支都编得过且覆盖完整。改了任何 .h 之后跑一遍。
.PHONY: check-all-headers
check-all-headers:
	@bash scripts/check_all_headers.sh

ui-test: | $(BUILD_DIR)
	@bash scripts/check_no_hardcoded_colors.sh
	$(CC) -O2 -Wall -Wextra -Isrc -include tests/host/hbos_shim.h \
		tests/host/test_json.c src/lib/json.c tests/host/json_alloc_stub.c \
		tests/host/hbos_string_wrap.c \
		-o $(BUILD_DIR)/test_json
	$(BUILD_DIR)/test_json
	$(CC) -O2 -Wall -Wextra -Isrc -include tests/host/hbos_shim.h \
		tests/host/test_theme.c src/ui/theme.c src/lib/json.c \
		tests/host/theme_fs_stub.c tests/host/json_alloc_stub.c \
		tests/host/hbos_string_wrap.c \
		-o $(BUILD_DIR)/test_theme
	$(BUILD_DIR)/test_theme
	$(CC) -O2 -Wall -Wextra -Isrc -include tests/host/hbos_shim.h \
		tests/host/test_widget.c src/ui/ui_widget.c src/ui/theme.c src/lib/json.c \
		tests/host/theme_fs_stub.c tests/host/widget_draw_stub.c \
		tests/host/json_alloc_stub.c \
		tests/host/hbos_string_wrap.c \
		-o $(BUILD_DIR)/test_widget
	$(BUILD_DIR)/test_widget
	$(CC) -O2 -Wall -Wextra -Isrc -include tests/host/hbos_shim.h \
		tests/host/test_controls.c src/ui/ui_controls.c src/ui/ui_widget.c \
		src/ui/theme.c src/lib/json.c tests/host/theme_fs_stub.c \
		tests/host/widget_draw_stub.c tests/host/json_alloc_stub.c \
		tests/host/hbos_string_wrap.c \
		-o $(BUILD_DIR)/test_controls
	$(BUILD_DIR)/test_controls
	$(CC) -O2 -Wall -Wextra -Isrc -include tests/host/hbos_shim.h \
		tests/host/test_wm.c src/ui/ui_app.c src/ui/ui_widget.c \
		src/ui/theme.c src/lib/json.c tests/host/theme_fs_stub.c \
		tests/host/widget_draw_stub.c tests/host/ui_alloc_host.c \
		tests/host/json_alloc_stub.c \
		tests/host/hbos_string_wrap.c \
		-o $(BUILD_DIR)/test_wm
	$(BUILD_DIR)/test_wm
	$(CC) -O2 -Wall -Wextra -Isrc -include tests/host/hbos_shim.h \
		tests/host/test_html.c $(SRC_GUI_DIR)/gui_html.c src/ui/theme.c src/lib/json.c \
		tests/host/theme_fs_stub.c tests/host/json_alloc_stub.c \
		tests/host/hbos_string_wrap.c \
		-o $(BUILD_DIR)/test_html
	$(BUILD_DIR)/test_html

# HAX 动画运行时（app/include/hax_anim.c）宿主机单测。
# 该文件同时被编进用户态 libc（见 USER_LIBC_SRCS），所以单测直接编同一份
# 源码，保证"测试过的就是跑起来的"。
hax-anim-test: | $(BUILD_DIR)
	$(CC) -O2 -Wall -Wextra -Iapp/include \
		tests/host/test_hax_anim.c app/include/hax_anim.c \
		-o $(BUILD_DIR)/test_hax_anim
	$(BUILD_DIR)/test_hax_anim

browser-test: | $(BUILD_DIR)
	$(CC) -O2 -Wall -Wextra -I$(SRC_GUI_DIR) \
		tests/test_browser_backend.c $(SRC_GUI_DIR)/browser_backend.c \
		$(SRC_GUI_DIR)/browser_layout.c \
		-o $(BUILD_DIR)/test_browser_backend
	$(BUILD_DIR)/test_browser_backend

hive-test: | $(BUILD_DIR)
	$(CC) -O2 -Wall -Wextra -Iapp/include -I$(SRC_USER_DIR) \
		scripts/test_hive_ui.c -o $(BUILD_DIR)/test_hive_ui
	$(BUILD_DIR)/test_hive_ui
	$(CC) -O2 -Wall -Wextra -Isrc -include tests/host/hbos_shim.h \
		scripts/test_hive_winsrv.c $(SRC_GUI_DIR)/winsrv.c \
		src/ui/theme.c src/lib/json.c tests/host/theme_fs_stub.c \
		tests/host/json_alloc_stub.c tests/host/hbos_string_wrap.c \
		-o $(BUILD_DIR)/test_hive_winsrv
	$(BUILD_DIR)/test_hive_winsrv
	@echo "✓ HIVE UI 1.4 event/layout/widget tests"

# exFAT 只读解析：合成卷 + （可选）真实 mkfs.exfat 镜像。
exfat-test: | $(BUILD_DIR)
	$(CC) -O2 -Wall -Wextra -Isrc tests/host/test_exfat.c src/exfat.c \
		src/lib/utf8.c src/i18n/utf8.c src/i18n/wcwidth.c \
		-o $(BUILD_DIR)/test_exfat
	$(BUILD_DIR)/test_exfat
	@if command -v mkfs.exfat >/dev/null 2>&1; then \
		img=$(BUILD_DIR)/test_exfat.img; \
		rm -f $$img; truncate -s 32M $$img; \
		mkfs.exfat -n HBOSTEST $$img >/dev/null 2>&1; \
		$(BUILD_DIR)/test_exfat $$img; \
		if command -v fsck.exfat >/dev/null 2>&1; then \
			if ! fsck.exfat -n $$img >/dev/null 2>&1; then \
				fsck.exfat -n $$img || true; exit 1; \
			fi; \
			echo "  [ok] fsck.exfat: clean"; \
		fi; \
	else \
		echo "  [skip] mkfs.exfat 不存在，跳过真实镜像用例"; \
	fi

# 脏区合并：相交取并集、超限退化整屏。
dirty-test: | $(BUILD_DIR)
	$(CC) -O2 -Wall -Wextra -I$(SRC_DIR) tests/host/test_dirty.c \
		$(SRC_GUI_DIR)/gui_dirty.c -o $(BUILD_DIR)/test_dirty
	$(BUILD_DIR)/test_dirty

# /etc/hbos-profile → 启动会话的降级矩阵。选择逻辑是纯函数，宿主直编即可
# 穷举：kde/hive/gnome/nogui/未知/大小写/CRLF/no-GUI 构建/KDE 缺标记。
# 为什么必须覆盖：这条链路最坏的失败形态是"静默当成别的桌面启动"，
# 在 QEMU 里看起来一切正常，只有单测能把它钉死。
boot-profile-test: | $(BUILD_DIR)
	$(CC) -O2 -Wall -Wextra -I$(SRC_DIR) tests/host/test_boot_profile.c \
		-o $(BUILD_DIR)/test_boot_profile
	$(BUILD_DIR)/test_boot_profile

# 概览排布：高度降序 / 同高按 x / 等比缩放。
ov-test: | $(BUILD_DIR)
	$(CC) -O2 -Wall -Wextra -I$(SRC_DIR) tests/host/test_overview.c \
		$(SRC_GUI_DIR)/overview_layout.c -o $(BUILD_DIR)/test_overview
	$(BUILD_DIR)/test_overview

# Wayland 地基：surface 双缓冲/脏区/释放、seat 焦点与事件队列。
wl-test: | $(BUILD_DIR)
	$(CC) -O2 -Wall -Wextra -I$(SRC_DIR) tests/host/test_wl.c \
		$(SRC_GUI_DIR)/wl/wl_surface.c $(SRC_GUI_DIR)/wl/wl_seat.c \
		$(SRC_GUI_DIR)/wl/wl_compositor.c \
		-o $(BUILD_DIR)/test_wl
	$(BUILD_DIR)/test_wl

# registry 事件流对真 libwayland 的可解析性：用服务端真实的 wl_wire.c 生成
# 252 字节，经 socketpair 喂给真 libwayland 客户端，数 global 回调次数。
# 纯宿主机，不需要 QEMU。
wl-libwayland-test: | $(BUILD_DIR)
	$(CC) -O2 -Wall -Wextra tests/host/wl_libwayland_replay.c \
		$(SRC_GUI_DIR)/wayland/core/wl_wire.c \
		$(shell pkg-config --cflags --libs wayland-client) \
		-o $(BUILD_DIR)/wl_libwayland_replay
	WAYLAND_DEBUG=1 $(BUILD_DIR)/wl_libwayland_replay

# 动效策略：总开关 / 两级权限 / 帧数上限。
fx-test: | $(BUILD_DIR)
	$(CC) -O2 -Wall -Wextra -I$(SRC_DIR) tests/host/test_gui_effects.c \
		$(SRC_GUI_DIR)/gui_effects.c -o $(BUILD_DIR)/test_gui_effects
	$(BUILD_DIR)/test_gui_effects

# GUI 侧宿主基准：gui_blit_argb8888 的单帧成本（并单独量出"每行扫 alpha"
# 那一遍的净开销）+ PNG 解码吞吐。确定性输入，重复跑稳定，不需要 QEMU。
#   make gui-bench
#   make gui-bench FRAMES=500
gui-bench: | $(BUILD_DIR)
	FRAMES=$(or $(FRAMES),200) bash scripts/bench_gui.sh

# 性能基线的统计口径回归（失败样本不得进统计、n 要如实、计时段要对）。
# 纯宿主；--with-qemu 那条才需要独占 QEMU，默认跳过。
perf-selftest: | $(BUILD_DIR)
	python3 tests/host/test_perf_baseline.py

# syscall 热点排行：从已有串口日志聚合，不跑 QEMU。
#   make sysprof-log LOG=build/tmp/r32-chromium2.log TOP=20
sysprof-log:
	python3 scripts/syscall_profile.py $(or $(LOG),build/tmp/*.log) --top $(or $(TOP),15)

# 最大化/还原几何语义：往返保真、重复最大化不污染快照、
# 最大化后标题栏按钮仍可点、吸附→最大化→还原、无快照回落。
wm-geo-test: | $(BUILD_DIR)
	$(CC) -O2 -Wall -Wextra -I$(SRC_DIR) tests/host/test_wm_geometry.c \
		$(SRC_GUI_DIR)/wm.c $(SRC_GUI_DIR)/gui_effects.c \
		-o $(BUILD_DIR)/test_wm_geometry
	$(BUILD_DIR)/test_wm_geometry

# 多级优先级就绪队列：优先级/FIFO/摘除/老化/计数一致性。
sched-test: | $(BUILD_DIR)
	$(CC) -O2 -Wall -Wextra -I$(SRC_DIR) tests/host/test_sched_core.c \
		$(SRC_DIR)/core/sched_core.c -o $(BUILD_DIR)/test_sched_core
	$(BUILD_DIR)/test_sched_core

# ext4 extent 映射：depth 0/1、空洞、unwritten、坏 magic。
ext4-test: | $(BUILD_DIR)
	$(CC) -O2 -Wall -Wextra -Isrc tests/host/test_ext4_extent.c \
		src/lib/ext4_extent.c -o $(BUILD_DIR)/test_ext4_extent
	$(BUILD_DIR)/test_ext4_extent

# UTF-8 严格解码：超长编码/代理区/越界/截断 必须拒绝。
utf8-test: | $(BUILD_DIR)
	$(CC) -O2 -Wall -Wextra -Isrc tests/host/test_utf8.c src/lib/utf8.c \
		src/i18n/utf8.c src/i18n/wcwidth.c -o $(BUILD_DIR)/test_utf8
	$(BUILD_DIR)/test_utf8

# 多语言核心：严格/容错解码、字素簇、wcwidth、字体回退链、locale 契约。
# 文件系统真写/真读：用真实 mkfs 镜像驱动同一份源码，e2fsck -fn 作独立裁判
ext2-write-test: | $(BUILD_DIR)
	BUILD_DIR=$(BUILD_DIR) bash tests/host/run_ext2_write.sh

ext4-read-test: | $(BUILD_DIR)
	BUILD_DIR=$(BUILD_DIR) bash tests/host/run_ext4_read.sh

tmpfs-test: | $(BUILD_DIR)
	BUILD_DIR=$(BUILD_DIR) bash tests/host/run_tmpfs.sh

# per-CPU 抢占计数（关 cpu0 不得影响其它核）
preempt-test: | $(BUILD_DIR)
	$(CC) -O2 -Wall -Wextra -Isrc -Itests/host \
		tests/host/test_preempt.c -o $(BUILD_DIR)/test_preempt
	$(BUILD_DIR)/test_preempt

# fd 访问模式规则（F_GETFL/F_SETFL/O_ACCMODE 的单一实现，src/fd.h）
fd-accmode-test: | $(BUILD_DIR)
	$(CC) -O2 -Wall -Wextra -Isrc -DHBOS_FD_FLAGS_ONLY \
		tests/host/test_fd_accmode.c -o $(BUILD_DIR)/test_fd_accmode
	$(BUILD_DIR)/test_fd_accmode

i18n-test: | $(BUILD_DIR)
	$(CC) -O2 -Wall -Wextra -Isrc tests/host/test_i18n.c \
		src/i18n/utf8.c src/i18n/wcwidth.c src/i18n/font_fallback.c \
		src/i18n/locale.c -o $(BUILD_DIR)/test_i18n
	$(BUILD_DIR)/test_i18n

# 分区表解析（MBR / EBR / GPT，含 CRC 负例）。
partition-test: | $(BUILD_DIR)
	$(CC) -O2 -Wall -Wextra -Isrc tests/host/test_partition.c src/partition.c \
		-o $(BUILD_DIR)/test_partition
	$(BUILD_DIR)/test_partition

hpt-policy-test: | $(BUILD_DIR)
	$(CC) -O2 -Wall -Wextra -Isrc tests/hpt_policy_test.c src/hpt_policy.c \
		-o $(BUILD_DIR)/hpt_policy_test
	$(BUILD_DIR)/hpt_policy_test

$(BUILD_DIR)/modules/hkernel_sample.hko: modules/hkernel_sample.c | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -m64 -mcmodel=large -fno-pic -fno-pie -mno-red-zone -ffreestanding \
		-O2 -Wall -Wextra -I$(SRC_DIR) -c $< -o $@

$(BUILD_DIR)/modules/%.hko: modules/%.c | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -m64 -mcmodel=large -fno-pic -fno-pie -mno-red-zone -ffreestanding \
		-O2 -Wall -Wextra -I$(SRC_DIR) -c $< -o $@

$(BUILD_DIR)/modules/%.so: modules/%.c | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -m64 -shared -fPIC -mno-red-zone -ffreestanding -nostdlib \
		-O2 -Wall -Wextra -I$(SRC_DIR) -Wl,--hash-style=sysv $< -o $@

hkernel-elf-test: $(BUILD_DIR)/modules/hkernel_sample.hko $(BUILD_DIR)/modules/linux_gpu_drm.so $(BUILD_DIR)/modules/linux_gpu_virtio.so | $(BUILD_DIR)
	$(CC) -O2 -Wall -Wextra -Isrc -Itests/host -include tests/host/hbos_shim.h \
		tests/hkernel_elf_test.c src/module.c tests/host/hbos_string_wrap.c \
		-o $(BUILD_DIR)/hkernel_elf_test
	$(BUILD_DIR)/hkernel_elf_test $(BUILD_DIR)/modules/hkernel_sample.hko $(BUILD_DIR)/modules/linux_gpu_drm.so $(BUILD_DIR)/modules/linux_gpu_virtio.so

ext2-format-test: | $(BUILD_DIR)
	@mkdir -p $(BUILD_DIR)/tmp
	$(CC) -O2 -Wall -Wextra -Isrc -Itests/host -include tests/host/hbos_shim.h \
		tests/host/test_ext2_format.c src/ext2.c src/lib/ext4_extent.c src/lib/crc32c.c \
		tests/host/host_fs_backend.c tests/host/hbos_string_wrap.c \
		-o $(BUILD_DIR)/test_ext2_format
	$(BUILD_DIR)/test_ext2_format $(BUILD_DIR)/tmp/test_ext2_format.img
	@if command -v e2fsck >/dev/null 2>&1; then \
		e2fsck -fn $(BUILD_DIR)/tmp/test_ext2_format.img; \
	fi
	@rm -f $(BUILD_DIR)/tmp/test_ext2_format.img

ext4-rw-test: | $(BUILD_DIR)
	@mkdir -p $(BUILD_DIR)/tmp
	$(CC) -O2 -Wall -Wextra -Isrc -Itests/host -include tests/host/hbos_shim.h \
		tests/host/test_ext4_rw.c src/ext2.c src/lib/ext4_extent.c src/lib/crc32c.c \
		tests/host/host_fs_backend.c tests/host/hbos_string_wrap.c \
		-o $(BUILD_DIR)/test_ext4_rw
	@truncate -s 32M $(BUILD_DIR)/tmp/test_ext4_rw.img
	$(BUILD_DIR)/test_ext4_rw $(BUILD_DIR)/tmp/test_ext4_rw.img
	@if command -v e2fsck >/dev/null 2>&1; then \
		e2fsck -fn $(BUILD_DIR)/tmp/test_ext4_rw.img; \
	fi
	@rm -f $(BUILD_DIR)/tmp/test_ext4_rw.img

xfs-test: | $(BUILD_DIR)
	@mkdir -p $(BUILD_DIR)/tmp
	$(CC) -O2 -Wall -Wextra -Isrc -Itests/host -include tests/host/hbos_shim.h \
		tests/host/test_xfs.c src/xfs.c src/lib/crc32c.c \
		tests/host/host_fs_backend.c tests/host/hbos_string_wrap.c \
		-o $(BUILD_DIR)/test_xfs
	@truncate -s 32M $(BUILD_DIR)/tmp/test_xfs.img
	$(BUILD_DIR)/test_xfs $(BUILD_DIR)/tmp/test_xfs.img
	@if command -v xfs_repair >/dev/null 2>&1; then \
		xfs_repair -n $(BUILD_DIR)/tmp/test_xfs.img; \
	fi
	@rm -f $(BUILD_DIR)/tmp/test_xfs.img

hid-parser-test: | $(BUILD_DIR)
	$(CC) -O2 -Wall -Wextra -Isrc tests/host/test_hid_parser.c \
		src/usb_hid_parser.c -o $(BUILD_DIR)/test_hid_parser
	$(BUILD_DIR)/test_hid_parser

linux-input-test: | $(BUILD_DIR)
	$(CC) -O2 -Wall -Wextra -DHBOS_HOST_TEST -Isrc \
		tests/linux_input_test.c src/input/linux_input.c \
		-o $(BUILD_DIR)/linux_input_test
	$(BUILD_DIR)/linux_input_test

hpt-convert-test:
	python3 tests/test_hpt_fetch_convert.py

hpt-upstream-test: | $(BUILD_DIR)
	$(CC) -O2 -Wall -Wextra -DHPT_HOST_TEST -IHPT/app \
		tests/host/test_hpt_upstream.c HPT/app/hpt_codec.c \
		HPT/app/hpt_upstream.c -lpthread -o $(BUILD_DIR)/test_hpt_upstream
	$(BUILD_DIR)/test_hpt_upstream

server-primitives-test: | $(BUILD_DIR)
	$(CC) -O2 -Wall -Wextra -Isrc -Isrc/net -Itests/host -include tests/host/hbos_shim.h \
		tests/host/test_server_primitives.c src/net/linux_stack.c \
		tests/host/hbos_string_wrap.c -o $(BUILD_DIR)/test_server_primitives
	$(BUILD_DIR)/test_server_primitives

# 宿主机测试总入口：CI 和本地都跑这一条。全部是宿主可执行测试，
# 不需要 QEMU、不需要 root，秒级到分钟级。
.PHONY: test
virtio-gpu-drm-test: | $(BUILD_DIR)
	gcc -O2 -Wall -Wextra -Isrc tests/host/test_virtio_gpu_drm.c -o $(BUILD_DIR)/test_virtio_gpu_drm
	./$(BUILD_DIR)/test_virtio_gpu_drm

test: check-headers ui-test de-test crypto-test hbfs-batch-test browser-test hive-test inflate-bench partition-test hpt-policy-test utf8-test i18n-test exfat-test ext4-test sched-test fx-test wm-geo-test wl-test ov-test dirty-test boot-profile-test hax-anim-test fd-accmode-test preempt-test ext2-write-test ext4-read-test ext4-rw-test xfs-test tmpfs-test hkernel-elf-test ext2-format-test hid-parser-test linux-input-test hpt-convert-test server-primitives-test hpt-upstream-test virtio-gpu-drm-test
	@echo "✓ 宿主机测试全部通过"

# 真实鼠标移动：QEMU monitor 注入 mouse_move，验证 QEMU → PS/2 → 内核
# 解析 → HIVE 指针 → 重绘 这条链路真的通了，而不是只看协议层过没过。
mouse-test: $(ISO_BIOS)
	TMPDIR=$(BUILD_DIR)/tmp python3 scripts/mouse_move_test.py --iso $(ISO_BIOS)

# 完整回归：宿主机单测 + 两个需要 QEMU 的集成用例。
# `test` 刻意保持快（CI 第一道门，20 秒量级）；`test-all` 是发布前
# 或本地全量验证，要跑 QEMU，几分钟。
test-all: test wl-proto-test mouse-test
	@echo "✓ 全部测试通过（宿主机单测 + QEMU 集成）"

hive-sync:
	@test -x "$(HIVE_REPO)/tools/sync-from-hbos.sh" || \
		{ echo "HIVE repository not found at $(HIVE_REPO)" >&2; exit 1; }
	$(MAKE) -C "$(HIVE_REPO)" sync HBOS_DIR="$(CURDIR)"

nogui:
	@$(MAKE) --no-print-directory BUILD_DIR=$(NOGUI_BUILD_DIR) \
		HBOS_ENABLE_GUI=0 HBOS_BUNDLE_APPS=0 iso
	@echo "✓ no-GUI BIOS: $(NOGUI_BUILD_DIR)/hbos-bios.iso"
	@echo "✓ no-GUI UEFI: $(NOGUI_BUILD_DIR)/hbos-uefi.iso"

nogui-bios:
	@$(MAKE) --no-print-directory BUILD_DIR=$(NOGUI_BUILD_DIR) \
		HBOS_ENABLE_GUI=0 HBOS_BUNDLE_APPS=0 bios-iso

nogui-uefi:
	@$(MAKE) --no-print-directory BUILD_DIR=$(NOGUI_BUILD_DIR) \
		HBOS_ENABLE_GUI=0 HBOS_BUNDLE_APPS=0 uefi-iso

nogui-smoke:
	bash scripts/smoke_nogui.sh

# issue #1 验收流程固化：FAT32 持久化全链路回归（QEMU 装卷/写文件/重启
# 回读 + 宿主机 fsck.fat/mtools 互认）
fat32-smoke:
	bash scripts/test_fat32_persist.sh

# docs/wiki/PERFORMANCE.md §6/§6.1 验收流程固化：IPv4 TCP 大响应端到端回归。
# QEMU + 宿主 python3 -m http.server，guest `wget -O -` 的串口正文与宿主
# 源文件逐字节比对；覆盖 142000（报告用例）、115200/113760（80 段边界两侧）、
# 42600（基准）、100000（落盘+重启回读）、分段无关性 300/600/900/1440，
# 以及"声明 Content-Length 大于实发字节"的截断错误路径。
tcp-bulk-test:
	bash scripts/test_tcp_bulk.sh

core-only:
	@$(MAKE) --no-print-directory BUILD_DIR=build-core \
		HBOS_ENABLE_GUI=1 HBOS_BUNDLE_APPS=0 HBOS_KERNEL_ONLY=1 iso

run-hdd: run-hdd-bios

# Display backend. GTK with zoom-to-fit=off allows free window resizing that
# updates the QEMU EDID block in real time so HBOS automatically adapts its
# resolution and DPI when the user drags the QEMU window border.
DISPLAY_OPT ?= -display sdl
VGA_OPT ?= -device VGA,vgamem_mb=32,edid=on,xres=1920,yres=1080
TABLET_OPT ?= -usb -device usb-tablet

run-nogui: run-nogui-bios

run-nogui-bios: nogui-bios
	$(QEMU_ENV) $(QEMU) -m 512M \
		-netdev user,id=net0 -device e1000,netdev=net0 \
		-cdrom $(NOGUI_BUILD_DIR)/hbos-bios.iso -boot d \
		-serial stdio $(VGA_OPT) -monitor none $(DISPLAY_OPT)

run-nogui-uefi: nogui-uefi
	@cp $(OVMF_VARS) $(NOGUI_BUILD_DIR)/OVMF_VARS_NOGUI.fd
	$(QEMU_ENV) $(QEMU) -machine q35 -m 512M \
		-drive if=pflash,format=raw,readonly=on,file=$(OVMF_CODE) \
		-drive if=pflash,format=raw,file=$(NOGUI_BUILD_DIR)/OVMF_VARS_NOGUI.fd \
		-netdev user,id=net0 -device e1000,netdev=net0 \
		-cdrom $(NOGUI_BUILD_DIR)/hbos-uefi.iso -boot d \
		-serial stdio $(VGA_OPT) -monitor none $(DISPLAY_OPT) -no-reboot

run-hdd-bios: $(INSTALL_IMG_BIOS)
	$(QEMU_ENV) $(QEMU) -m 512M \
		-device ich9-ahci,id=ahci \
		-drive file=$(INSTALL_IMG_BIOS),format=raw,if=none,id=hd0 \
		-device ide-hd,drive=hd0,bus=ahci.0 \
		-netdev user,id=net0 -device e1000,netdev=net0 \
		-boot c -serial stdio $(VGA_OPT) $(TABLET_OPT) -monitor none $(DISPLAY_OPT)

run-hdd-uefi: $(INSTALL_IMG_UEFI)
	@cp $(OVMF_VARS) $(BUILD_DIR)/OVMF_VARS_HDD.fd
	$(QEMU_ENV) $(QEMU) -machine q35 -m 512M \
		-drive if=pflash,format=raw,readonly=on,file=$(OVMF_CODE) \
		-drive if=pflash,format=raw,file=$(BUILD_DIR)/OVMF_VARS_HDD.fd \
		-device ich9-ahci,id=ahci \
		-drive file=$(INSTALL_IMG_UEFI),format=raw,if=none,id=hd0 \
		-device ide-hd,drive=hd0,bus=ahci.0 \
		-netdev user,id=net0 -device e1000,netdev=net0 \
		-boot c -serial stdio -monitor none $(VGA_OPT) $(TABLET_OPT) $(DISPLAY_OPT) -no-reboot

run-bios-disk: $(ISO_BIOS) $(DISK_IMG)
	$(QEMU_ENV) $(QEMU) -m 512M \
		-drive file=$(DISK_IMG),format=raw,if=ide,index=0,media=disk \
		-netdev user,id=net0 -device e1000,netdev=net0 \
		-cdrom $(ISO_BIOS) -boot d \
		-serial stdio -vga std -monitor none

run-bios-ahci: $(ISO_BIOS) $(DISK_IMG)
	$(QEMU_ENV) $(QEMU) -m 512M \
		-device ich9-ahci,id=ahci \
		-drive file=$(DISK_IMG),format=raw,if=none,id=hd0 \
		-device ide-hd,drive=hd0,bus=ahci.0 \
		-netdev user,id=net0 -device e1000,netdev=net0 \
		-cdrom $(ISO_BIOS) -boot d \
		-serial stdio -vga std -monitor none

KDE_ROOTFS ?= $(BUILD_DIR)/tmp/kwin_root
KDE_IMG ?= $(BUILD_DIR)/hbos-kde-chromium.img
# 镜像由 rootfs 树 + 打包脚本共同决定。
KDE_IMG_DEPS := scripts/mk_kde_image.sh \
                $(wildcard scripts/kde-rootfs/etc/hbos-autostart) \
                $(wildcard scripts/kde-rootfs/etc/hbos-profile) \
                $(wildcard scripts/kde-rootfs/usr/bin/*) \
                scripts/kde-rootfs/etc/xdg/kwinrulesrc \
                scripts/kde-rootfs/usr/share/plasma/look-and-feel/org.kde.breeze.desktop/contents/layouts/org.kde.plasma.desktop-layout.js \
                tests/linux_loopback.c
# 4096M 不够：实测 plasmashell 在 KDE+Chromium 并存时会
#   [MMAP] fail err=12 (ENOMEM) 映射 libxml2.so.2 失败 -> kickoff 加载失败 -> SIGSEGV
# 6144M 下 mmap_fail=0 / segv=0 / "Did not find a valid screen" 也消失。
KDE_MEM ?= 6144M
# 显示后端：gtk = 真窗口，人可以看画面并移动鼠标（推荐给人用）；
# none = 无窗口，只给自动化验证用（screendump 仍可取帧）。
KDE_DISPLAY ?= gtk
# KDE 交付默认按 4 核启动（支持 1~8 核），单核/双核仍可显式传 KDE_SMP=1 或 KDE_SMP=2。
KDE_SMP ?= 4

# 打 KDE + Chromium 磁盘镜像（`make run-kde` 的第一个前提）。
# 只在镜像缺失、打包脚本/依赖 deb 变新、或 rootfs 里有比镜像更新的文件时才重打；
# rootfs 是 2 GiB 级目录树，无条件重打会让每次 run-kde 多等一分钟。
# 依赖 kde-img-check 是为了让 make 每次都进配方做一次廉价的"rootfs 是否更新"
# 判断 —— 纯文件依赖表达不了"目录内容比镜像新"，目录 mtime 只在增删时变。
kde-image kde-img: $(KDE_IMG)

kde-img-check:
	@:

$(KDE_IMG): $(KDE_IMG_DEPS) kde-img-check
	@if [ ! -d "$(KDE_ROOTFS)" ]; then \
		echo "错误: 缺少 KDE rootfs 目录 $(KDE_ROOTFS)"; \
		echo "      需要先准备 KDE + Chromium 用户态树（deb 解包后的 /usr 等）。"; \
		exit 1; \
	fi
	@if [ -f "$@" ] && [ -z "$(filter-out kde-img-check,$?)" ] && \
	    [ -z "$$(find $(KDE_ROOTFS) -newer $@ -print -quit 2>/dev/null)" ]; then \
		echo "KDE 镜像已是最新: $@"; \
	else \
		echo ">>> 构建 KDE + Chromium 磁盘镜像 $(KDE_IMG)（rootfs $(KDE_ROOTFS)）"; \
		TMPDIR=$(CURDIR)/$(BUILD_DIR)/tmp \
			bash scripts/mk_kde_image.sh $(KDE_ROOTFS) $@ || exit 1; \
	fi

run-kde: $(ISO_BIOS) $(KDE_IMG)
	@# 用 fuser 精确查镜像写锁持有者，不要用 pgrep -f（会匹配到 make 自己）。
	@if command -v fuser >/dev/null 2>&1 && fuser "$(KDE_IMG)" >/dev/null 2>&1; then \
		echo "错误: 已有进程占用 $(KDE_IMG)（可能是另一个 QEMU）"; \
		fuser -v "$(KDE_IMG)" 2>&1 | head -5; \
		echo "      先关掉它，否则镜像写锁拿不到。"; \
		exit 1; \
	fi
	@mkdir -p $(BUILD_DIR)/tmp/monitor
	@echo "画面/日志同时提供给监控面板: python3 scripts/kde_monitor.py"
	@echo "  http://127.0.0.1:8770/   （左上是画面，右下是 serial 日志）"
	@# serial 同时给两个消费者：
	@#   - 终端（stdio）：像以前一样实时滚动打印
	@#   - 文件（build/tmp/monitor/serial.log）：给监控面板读写干净的纯文本
	@# 用 tee 分流；QEMU 放后台 + wait，避免退出信号被管道吃掉。
	@rm -f $(BUILD_DIR)/tmp/monitor/serial.log
	@$(QEMU_ENV) $(QEMU) -m $(KDE_MEM) -smp $(KDE_SMP) -enable-kvm -cpu host \
		-audiodev pa,id=hbos-audio \
		-device ich9-ahci,id=ahci \
		-device AC97,audiodev=hbos-audio \
		-drive id=disk0,file=$(KDE_IMG),format=raw,if=none \
		-device ide-hd,drive=disk0,bus=ahci.0 \
		-netdev user,id=hbosnet -device e1000,netdev=hbosnet \
		-cdrom $(ISO_BIOS) -boot d \
		-monitor unix:$(BUILD_DIR)/tmp/monitor/mon.sock,server,nowait \
		-device qemu-xhci -device usb-tablet \
		-vga std -display $(KDE_DISPLAY) -serial stdio \
		| tee $(BUILD_DIR)/tmp/monitor/serial.log
	@echo ""
	@echo "QEMU 已退出。完整 serial 日志: $(BUILD_DIR)/tmp/monitor/serial.log"

# VirGL 3D 硬件加速启动（需要宿主机 QEMU 支持 virtio-vga-gl + OpenGL 显示后端）
run-kde-gl: $(ISO_BIOS) $(KDE_IMG)
	@if command -v fuser >/dev/null 2>&1 && fuser "$(KDE_IMG)" >/dev/null 2>&1; then \
		echo "错误: 已有进程占用 $(KDE_IMG)"; exit 1; \
	fi
	@mkdir -p $(BUILD_DIR)/tmp/monitor
	@rm -f $(BUILD_DIR)/tmp/monitor/serial.log
	@$(QEMU_ENV) $(QEMU) -m $(KDE_MEM) -smp $(KDE_SMP) -enable-kvm -cpu host \
		-audiodev pa,id=hbos-audio \
		-device ich9-ahci,id=ahci \
		-device AC97,audiodev=hbos-audio \
		-drive id=disk0,file=$(KDE_IMG),format=raw,if=none \
		-device ide-hd,drive=disk0,bus=ahci.0 \
		-netdev user,id=hbosnet -device e1000,netdev=hbosnet \
		-cdrom $(ISO_BIOS) -boot d \
		-monitor unix:$(BUILD_DIR)/tmp/monitor/mon.sock,server,nowait \
		-device qemu-xhci -device usb-tablet \
		-vga none -device virtio-vga-gl -display $(or $(KDE_GL_DISPLAY),gtk,gl=on) -serial stdio \
		| tee $(BUILD_DIR)/tmp/monitor/serial.log

# 自动验收：启动 VM，按时间采样，判定「面板 / 桌面壁纸 / 窗口」是否达成。
# 单核下面板约需 400~600 秒才出现，默认观测 700 秒。
kde-accept: $(ISO_BIOS)
	@bash scripts/kde_accept.sh --secs $(or $(ACCEPT_SECS),700)


limine-uefi: $(LIMINE_EFI)

$(LIMINE_EFI):
	$(MAKE) -C limine-bin limine-uefi-x86-64 BUILD_UEFI_X86_64=limine-uefi-x86-64

$(UEFI_CD_IMG): $(KERNEL_BIOS) $(LIMINE_EFI) $(LIMINE_CONF)
	@rm -f $@
	@dd if=/dev/zero of=$@ bs=512 count=98304 2>/dev/null
	@mformat -i $@ -h 64 -t 96 -s 16 -N 12345678 ::
	@mmd -i $@ ::/EFI ::/EFI/BOOT ::/boot
	@mcopy -D o -m -i $@ $(LIMINE_EFI) ::/EFI/BOOT/BOOTX64.EFI
	@mcopy -D o -m -i $@ $(LIMINE_CONF) ::/limine.conf
	@mcopy -D o -m -i $@ $(KERNEL_BIOS) ::/boot/hbos.bin

$(UEFI_IMG): $(KERNEL_BIOS) $(LIMINE_EFI) $(LIMINE_CONF)
	@rm -f $@
	@truncate -s 64M $@
	@mkfs.fat -F 32 $@ >/dev/null
	@mmd -i $@ ::/EFI ::/EFI/BOOT ::/boot
	@mcopy -i $@ $(LIMINE_EFI) ::/EFI/BOOT/BOOTX64.EFI
	@mcopy -i $@ $(LIMINE_CONF) ::/limine.conf
	@mcopy -i $@ $(KERNEL_BIOS) ::/boot/hbos.bin
	@echo "✓ UEFI FAT image: $@"

uefi: $(ISO_UEFI)

uefi-img: $(UEFI_IMG)

run-uefi: run-hdd-uefi

run-iso-uefi: run-uefi-ahci

run-uefi-nodisk: $(ISO_UEFI)
	@cp $(OVMF_VARS) $(BUILD_DIR)/OVMF_VARS_UEFI.fd
	$(QEMU_ENV) $(QEMU) -machine q35 -m 512M \
		-drive if=pflash,format=raw,readonly=on,file=$(OVMF_CODE) \
		-drive if=pflash,format=raw,file=$(BUILD_DIR)/OVMF_VARS_UEFI.fd \
		-netdev user,id=net0 -device e1000,netdev=net0 \
		-cdrom $(ISO_UEFI) -boot d \
		-serial none -vga std -monitor none -no-reboot

run-uefi-img: $(UEFI_IMG)
	@cp $(OVMF_VARS) $(BUILD_DIR)/OVMF_VARS_UEFI.fd
	$(QEMU_ENV) $(QEMU) -machine q35 -m 512M \
		-drive if=pflash,format=raw,readonly=on,file=$(OVMF_CODE) \
		-drive if=pflash,format=raw,file=$(BUILD_DIR)/OVMF_VARS_UEFI.fd \
		-drive file=$(UEFI_IMG),format=raw,if=virtio \
		-netdev user,id=net0 -device e1000,netdev=net0 \
		-serial none -vga std -monitor none -no-reboot

run-uefi-headless: $(ISO_UEFI)
	@cp $(OVMF_VARS) $(BUILD_DIR)/OVMF_VARS_UEFI.fd
	$(QEMU_ENV) $(QEMU) -machine q35 -m 512M \
		-drive if=pflash,format=raw,readonly=on,file=$(OVMF_CODE) \
		-drive if=pflash,format=raw,file=$(BUILD_DIR)/OVMF_VARS_UEFI.fd \
		-netdev user,id=net0 -device e1000,netdev=net0 \
		-cdrom $(ISO_UEFI) -boot d \
		-serial stdio -monitor none -display none -no-reboot

run-uefi-disk: $(ISO_UEFI) $(DISK_IMG)
	@cp $(OVMF_VARS) $(BUILD_DIR)/OVMF_VARS_UEFI.fd
	$(QEMU_ENV) $(QEMU) -machine q35 -m 512M \
		-drive if=pflash,format=raw,readonly=on,file=$(OVMF_CODE) \
		-drive if=pflash,format=raw,file=$(BUILD_DIR)/OVMF_VARS_UEFI.fd \
		-drive file=$(DISK_IMG),format=raw,if=ide,index=0,media=disk \
		-netdev user,id=net0 -device e1000,netdev=net0 \
		-cdrom $(ISO_UEFI) -boot d \
		-serial stdio -monitor none -vga std -no-reboot

run-uefi-ahci: $(ISO_UEFI) $(DISK_IMG)
	@cp $(OVMF_VARS) $(BUILD_DIR)/OVMF_VARS_UEFI.fd
	$(QEMU_ENV) $(QEMU) -machine q35 -m 512M \
		-drive if=pflash,format=raw,readonly=on,file=$(OVMF_CODE) \
		-drive if=pflash,format=raw,file=$(BUILD_DIR)/OVMF_VARS_UEFI.fd \
		-device ich9-ahci,id=ahci \
		-drive file=$(DISK_IMG),format=raw,if=none,id=hd0 \
		-device ide-hd,drive=hd0,bus=ahci.0 \
		-netdev user,id=net0 -device e1000,netdev=net0 \
		-cdrom $(ISO_UEFI) -boot d \
		-serial stdio -monitor none -vga std -no-reboot

# ============================================================
# User-space ring3 programs
# ============================================================

USER_PROG_DIR = $(SRC_USER_DIR)/progs
USER_LIBC_DIR = $(SRC_USER_DIR)/libc
USER_BUILD_DIR = $(BUILD_DIR)/user

USER_CFLAGS = -m64 -mcmodel=large -ffreestanding -fno-stack-protector -fno-pic -fno-pie \
              -mno-red-zone -mno-80387 -mno-mmx -mno-sse -mno-sse2 -O2 -Wall -Wextra \
              -I$(SRC_USER_DIR)/libc -I$(SRC_USER_DIR)

USER_LDFLAGS = -m elf_x86_64 -static -nostdlib -T user.ld

USER_LIBC_SRCS = \
	$(USER_LIBC_DIR)/crt0.c \
	$(USER_LIBC_DIR)/syscall.c \
	$(USER_LIBC_DIR)/string.c \
	$(USER_LIBC_DIR)/stdlib.c \
	$(USER_LIBC_DIR)/stdio.c \
	$(USER_LIBC_DIR)/socket.c \
	$(USER_LIBC_DIR)/dlfcn.c \
	$(USER_LIBC_DIR)/dirent.c \
	$(USER_LIBC_DIR)/unistd.c \
	$(USER_LIBC_DIR)/errno.c \
	$(USER_LIBC_DIR)/fcntl.c \
	$(USER_LIBC_DIR)/time.c \
	$(USER_LIBC_DIR)/stat.c \
	$(USER_LIBC_DIR)/wait.c \
	$(USER_LIBC_DIR)/getopt.c \
	$(USER_LIBC_DIR)/netdb.c \
	$(USER_LIBC_DIR)/timerfd.c \
	$(USER_LIBC_DIR)/statfs.c \
	$(USER_LIBC_DIR)/signalfd.c

USER_LIBC_OBJS = $(USER_LIBC_SRCS:$(SRC_DIR)/%.c=$(BUILD_DIR)/%.o) $(BUILD_DIR)/user/libc/setjmp.o

# HAX 动画运行时（app/include/hax_anim.c）属于"用户态 libc"的一部分：
# 它被所有 .hax 应用链接，同时不依赖内核头。单独列一份并给显式编译规则，
# 因为它不在 $(SRC_DIR) 下，套不进上面的模式替换。
HAX_ANIM_SRC  = app/include/hax_anim.c
HAX_ANIM_OBJ  = $(BUILD_DIR)/app/include/hax_anim.o
USER_LIBC_OBJS += $(HAX_ANIM_OBJ)
$(HAX_ANIM_OBJ): $(HAX_ANIM_SRC) app/include/hax_anim.h | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -c $(USER_CFLAGS) $(HAX_ANIM_SRC) -o $@
# ── HAX 应用：多结构模式自动编译并打包进内核 ─────────────────────────
# 编译规则已模块化迁移到 HAX-Compile 仓库（mk/hax-apps.mk，含 .hax 内嵌
# 图标支持），这里负责：启用时 include 该模块、汇总 HAX_ALL_BINS、
# 调用 genhax.py 生成清单与二进制 blob 嵌入内核（incbin 进 hax_blob.asm）。
# 布局（详见 HAX-Compile/README.md）：
#   1. $(APP_DIR)/<name>.c          单文件应用
#   2. $(APP_DIR)/<name>/           多文件应用
#   3. $(APP_DIR)/lib/<lib>/        独立库
HBOS_COMPAT_SMOKE ?= 0
HBOS_MUSL_SYSROOT ?=
HBOS_GLIBC_LIBDIR ?= $(patsubst %/libc.so.6,%,$(firstword $(wildcard /lib/x86_64-linux-gnu/libc.so.6 /usr/lib/libc.so.6)))
ifeq ($(HBOS_BUNDLE_APPS),1)
HAX_APPS_MK := $(wildcard $(HAX_COMPILE_DIR)/mk/hax-apps.mk)
ifneq ($(strip $(HAX_APPS_MK)),)
include $(HAX_APPS_MK)
else
$(error HAX-Compile 模块缺失：找不到 $(HAX_COMPILE_DIR)/mk/hax-apps.mk。修法：make deps（等价于 git submodule update --init --recursive），或 make HBOS_BUNDLE_APPS=0 先跳过 .hax 应用；详见 README「全新 clone 构建不动」)
endif
HAX_ALL_BINS = $(HAX_APP_BINS) $(HAX_DIR_APP_BINS) $(HAX_PREBUILT) $(BUILD_DIR)/app/tcc.hax \
	$(BUILD_DIR)/app/js.hax $(BUSYBOX_HAX)
ifneq ($(strip $(HBOS_GLIBC_LIBDIR)),)
HAX_ALL_BINS += $(BUILD_DIR)/tests/linux_glibc.hax \
	$(BUILD_DIR)/tests/linux_glibc_loader.hax \
	$(BUILD_DIR)/tests/linux_glibc_libc.hax
endif
ifeq ($(HBOS_COMPAT_SMOKE),1)
HAX_ALL_BINS += $(BUILD_DIR)/tests/linux_compat_thread.hax \
	$(BUILD_DIR)/tests/linux_socket2.hax \
	$(BUILD_DIR)/tests/linux_sockpoll.hax \
	$(BUILD_DIR)/tests/linux_nbconnect.hax \
	$(BUILD_DIR)/tests/linux_dns.hax \
	$(BUILD_DIR)/tests/linux_timerfd.hax \
	$(BUILD_DIR)/tests/linux_sysinfo2.hax \
	$(BUILD_DIR)/tests/linux_signalfd.hax \
	$(BUILD_DIR)/tests/linux_mremap.hax \
	$(BUILD_DIR)/tests/linux_clone3.hax \
	$(BUILD_DIR)/tests/linux_inotify.hax \
	$(BUILD_DIR)/tests/linux_syscall.hax \
	$(BUILD_DIR)/tests/linux_pie.hax \
	$(BUILD_DIR)/tests/linux_dynamic.hax \
	$(BUILD_DIR)/tests/linux_interp.hax \
	$(BUILD_DIR)/tests/linux_abi.hax \
	$(BUILD_DIR)/tests/linux_signal.hax \
	$(BUILD_DIR)/tests/linux_signal_siginfo.hax \
	$(BUILD_DIR)/tests/linux_mprotect.hax \
	$(BUILD_DIR)/tests/linux_mmap_reclaim.hax \
	$(BUILD_DIR)/tests/linux_file_mmap.hax \
	$(BUILD_DIR)/tests/linux_process_abi.hax \
	$(BUILD_DIR)/tests/linux_dlopen.hax \
	$(BUILD_DIR)/tests/linux_dlopen_lib.hax \
	$(BUILD_DIR)/tests/linux_dlopen_deps.hax \
	$(BUILD_DIR)/tests/linux_dlopen_dep_root.hax \
	$(BUILD_DIR)/tests/linux_dlopen_dep_leaf.hax \
	$(BUILD_DIR)/tests/linux_epoll_et.hax
ifneq ($(strip $(HBOS_MUSL_SYSROOT)),)
HAX_ALL_BINS += $(BUILD_DIR)/tests/linux_musl.hax \
	$(BUILD_DIR)/tests/linux_musl_pthread.hax \
	$(BUILD_DIR)/tests/linux_musl_loader.hax \
	$(BUILD_DIR)/tests/linux_musl_stream.hax
endif
endif
else
HAX_APP_SRCS =
HAX_APP_BINS =
HAX_PREBUILT =
HAX_ALL_BINS =
endif
# （HAX_BLOB/HAX_MANIFEST/HAX_MODE_STAMP/HAX_OBJS 定义见上方 mk/secure_net.mk
#   include 之后——必须先于 $(KERNEL_BIOS) 链接规则出现。）
# ── 商店演示应用（只在 HPT 仓库里，不内置进镜像）────────────────────
# 「软件商店」要能演示"装一个真正的 GUI 程序"，镜像里就得有一个**未安装**
# 的图形应用到。它走和内置应用一样的 HAX 编译流程，但产物不进
# HAX_ALL_BINS，只作为 HPT 仓库的一个包存在：用户在商店里装完，开始菜单
# 和桌面才会出现「画板」。
STORE_DEMO_DIR = $(BUILD_DIR)/store-demo
STORE_DEMO_HAX = $(STORE_DEMO_DIR)/hivepaint.hax $(STORE_DEMO_DIR)/ninvaders.hax

$(STORE_DEMO_DIR)/hivepaint.hax: store-demo/paint.c app/include/hax.h | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -c $(USER_CFLAGS) -Iapp/include store-demo/paint.c -o $(STORE_DEMO_DIR)/paint.o
	$(LD) $(USER_LDFLAGS) $(USER_LIBC_OBJS) $(STORE_DEMO_DIR)/paint.o -o $@
	@echo "✓ hax app (store demo): $@"

# nInvaders：Debian 源码包 ninvaders 0.1.1 的原版游戏逻辑 + 我们的
# ncurses→HAX 兼容层（store-demo/compat、store-demo/haxnc.c）。
NINVADERS_SRC = store-demo/vendor/ninvaders-0.1.1
NINVADERS_OBJS = $(STORE_DEMO_DIR)/ni_main.o $(STORE_DEMO_DIR)/ni_globals.o \
	$(STORE_DEMO_DIR)/ni_view.o $(STORE_DEMO_DIR)/ni_player.o \
	$(STORE_DEMO_DIR)/ni_aliens.o $(STORE_DEMO_DIR)/ni_ufo.o \
	$(STORE_DEMO_DIR)/ni_haxnc.o
NINVADERS_CFLAGS = $(USER_CFLAGS) -fcommon -DHAX_PORT -Wno-unused-parameter \
	-Istore-demo/compat -I$(NINVADERS_SRC) -Iapp/include

$(STORE_DEMO_DIR)/ni_main.o: $(NINVADERS_SRC)/nInvaders.c | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -c $(NINVADERS_CFLAGS) $< -o $@
$(STORE_DEMO_DIR)/ni_%.o: $(NINVADERS_SRC)/%.c | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -c $(NINVADERS_CFLAGS) $< -o $@
$(STORE_DEMO_DIR)/ni_haxnc.o: store-demo/haxnc.c store-demo/hax_font8x16.h | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -c $(NINVADERS_CFLAGS) store-demo/haxnc.c -o $@
$(STORE_DEMO_DIR)/ninvaders.hax: $(NINVADERS_OBJS)
	$(LD) $(USER_LDFLAGS) $(USER_LIBC_OBJS) $(NINVADERS_OBJS) -o $@
	@echo "✓ hax game (Debian nInvaders port): $@"

# ── 内置 HPT 软件仓库 ─────────────────────────────────────────────────
# 把打包在镜像里的 HAX 应用生成一份 HPT 仓库（Packages + pool/），打成 blob
# 经 hpt_repo_blob.asm incbin 嵌入内核，开机由 src/tools/hpt_repo_seed.c
# 解包到 ramfs /packages，让 `run hpt list/install/remove` 开箱可用。
# （放在 HAX 模块之后：$(HPT_REPO_PACKAGES) 依赖 $(HAX_ALL_BINS)）
HPT_REPO_DIR       = $(BUILD_DIR)/hpt-repo
HPT_REPO_PACKAGES  = $(HPT_REPO_DIR)/Packages
HPT_REPO_BIN       = $(BUILD_DIR)/hpt-repo.bin

$(BUILD_DIR)/hpt-repo:
	mkdir -p $@

$(HPT_REPO_PACKAGES): tools/genhpt_repo.py $(HAX_ALL_BINS) $(STORE_DEMO_HAX) $(BUILD_DIR)/modules/linux_gpu_drm.so $(BUILD_DIR)/modules/linux_gpu_drm.hko $(BUILD_DIR)/modules/linux_gpu_virtio.so $(BUILD_DIR)/modules/linux_gpu_virtio.hko | $(BUILD_DIR)/hpt-repo
	rm -f $(HPT_REPO_DIR)/*.hax
	python3 tools/genhpt_repo.py $(BUILD_DIR)/app $(HPT_REPO_DIR) $(STORE_DEMO_DIR)

$(HPT_REPO_BIN): tools/genhptblob.py $(HPT_REPO_PACKAGES)
	python3 tools/genhptblob.py $(HPT_REPO_DIR) $@

# hpt-repo.bin 未压缩时 1.1 MB，压到约 40%。运行时由 hpt_repo_seed.c 解压。
HPT_REPO_PACKED = $(BUILD_DIR)/hpt-repo.pack
$(HPT_REPO_PACKED): $(HPT_REPO_BIN) tools/pack_blob.py
	@python3 tools/pack_blob.py $(HPT_REPO_BIN) $@ --raw 

$(BUILD_DIR)/user/hpt_repo_blob.o: $(SRC_USER_DIR)/hpt_repo_blob.asm $(HPT_REPO_PACKED) | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(AS) $(ASFLAGS) $< -o $@
USER_LINUX_COMPAT_OBJ = $(BUILD_DIR)/user/libc/linux.o
USER_LINUX_COMPAT_LIB = $(BUILD_DIR)/user/libhboslinux.a

.PHONY: linux-compat-lib linux-thread-test-bin
linux-compat-lib: $(USER_LINUX_COMPAT_LIB)

$(USER_LINUX_COMPAT_LIB): $(USER_LINUX_COMPAT_OBJ) | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(AR) rcs $@ $<
	@echo "✓ Linux compatibility library: $@"

linux-thread-test-bin: $(BUILD_DIR)/tests/linux_compat_thread.hax

$(BUILD_DIR)/tests/linux_compat_thread.hax: tests/linux_compat_thread.c $(USER_LIBC_OBJS) $(USER_LINUX_COMPAT_LIB) | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -c $(USER_CFLAGS) $< -o $(BUILD_DIR)/tests/linux_compat_thread.o
	$(LD) $(USER_LDFLAGS) $(USER_LIBC_OBJS) $(BUILD_DIR)/tests/linux_compat_thread.o $(USER_LINUX_COMPAT_LIB) -o $@
	@echo "✓ Linux thread test binary: $@"

$(BUILD_DIR)/tests/linux_socket2.hax: tests/linux_socket2.c $(USER_LIBC_OBJS) $(USER_LINUX_COMPAT_LIB) | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -c $(USER_CFLAGS) $< -o $(BUILD_DIR)/tests/linux_socket2.o
	$(LD) $(USER_LDFLAGS) $(USER_LIBC_OBJS) $(BUILD_DIR)/tests/linux_socket2.o $(USER_LINUX_COMPAT_LIB) -o $@
	@echo "✓ Linux AF_INET dual-socket test binary: $@"

$(BUILD_DIR)/tests/linux_sockpoll.hax: tests/linux_sockpoll.c $(USER_LIBC_OBJS) $(USER_LINUX_COMPAT_LIB) | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -c $(USER_CFLAGS) $< -o $(BUILD_DIR)/tests/linux_sockpoll.o
	$(LD) $(USER_LDFLAGS) $(USER_LIBC_OBJS) $(BUILD_DIR)/tests/linux_sockpoll.o $(USER_LINUX_COMPAT_LIB) -o $@
	@echo "✓ Linux AF_INET poll-readiness test binary: $@"

$(BUILD_DIR)/tests/linux_nbconnect.hax: tests/linux_nbconnect.c $(USER_LIBC_OBJS) $(USER_LINUX_COMPAT_LIB) | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -c $(USER_CFLAGS) $< -o $(BUILD_DIR)/tests/linux_nbconnect.o
	$(LD) $(USER_LDFLAGS) $(USER_LIBC_OBJS) $(BUILD_DIR)/tests/linux_nbconnect.o $(USER_LINUX_COMPAT_LIB) -o $@
	@echo "✓ Linux non-blocking connect test binary: $@"

$(BUILD_DIR)/tests/linux_dns.hax: tests/linux_dns.c $(USER_LIBC_OBJS) $(USER_LINUX_COMPAT_LIB) | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -c $(USER_CFLAGS) $< -o $(BUILD_DIR)/tests/linux_dns.o
	$(LD) $(USER_LDFLAGS) $(USER_LIBC_OBJS) $(BUILD_DIR)/tests/linux_dns.o $(USER_LINUX_COMPAT_LIB) -o $@
	@echo "✓ Linux getaddrinfo/gethostbyname test binary: $@"

$(BUILD_DIR)/tests/linux_timerfd.hax: tests/linux_timerfd.c $(USER_LIBC_OBJS) $(USER_LINUX_COMPAT_LIB) | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -c $(USER_CFLAGS) $< -o $(BUILD_DIR)/tests/linux_timerfd.o
	$(LD) $(USER_LDFLAGS) $(USER_LIBC_OBJS) $(BUILD_DIR)/tests/linux_timerfd.o $(USER_LINUX_COMPAT_LIB) -o $@
	@echo "✓ Linux timerfd test binary: $@"

$(BUILD_DIR)/tests/linux_sysinfo2.hax: tests/linux_sysinfo2.c $(USER_LIBC_OBJS) $(USER_LINUX_COMPAT_LIB) | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -c $(USER_CFLAGS) $< -o $(BUILD_DIR)/tests/linux_sysinfo2.o
	$(LD) $(USER_LDFLAGS) $(USER_LIBC_OBJS) $(BUILD_DIR)/tests/linux_sysinfo2.o $(USER_LINUX_COMPAT_LIB) -o $@
	@echo "✓ Linux sysinfo/sockopt test binary: $@"

$(BUILD_DIR)/tests/linux_signalfd.hax: tests/linux_signalfd.c $(USER_LIBC_OBJS) $(USER_LINUX_COMPAT_LIB) | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -c $(USER_CFLAGS) $< -o $(BUILD_DIR)/tests/linux_signalfd.o
	$(LD) $(USER_LDFLAGS) $(USER_LIBC_OBJS) $(BUILD_DIR)/tests/linux_signalfd.o $(USER_LINUX_COMPAT_LIB) -o $@
	@echo "✓ Linux signalfd test binary: $@"

$(BUILD_DIR)/tests/linux_mremap.hax: tests/linux_mremap.c $(USER_LIBC_OBJS) $(USER_LINUX_COMPAT_LIB) | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -c $(USER_CFLAGS) $< -o $(BUILD_DIR)/tests/linux_mremap.o
	$(LD) $(USER_LDFLAGS) $(USER_LIBC_OBJS) $(BUILD_DIR)/tests/linux_mremap.o $(USER_LINUX_COMPAT_LIB) -o $@
	@echo "✓ Linux mremap test binary: $@"

$(BUILD_DIR)/tests/linux_clone3.hax: tests/linux_clone3.c tests/linux_clone3.asm \
		$(USER_LIBC_OBJS) $(USER_LINUX_COMPAT_LIB) | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -c $(USER_CFLAGS) tests/linux_clone3.c -o $(BUILD_DIR)/tests/linux_clone3.o
	$(AS) $(ASFLAGS) tests/linux_clone3.asm -o $(BUILD_DIR)/tests/linux_clone3_asm.o
	$(LD) $(USER_LDFLAGS) $(USER_LIBC_OBJS) \
		$(BUILD_DIR)/tests/linux_clone3.o $(BUILD_DIR)/tests/linux_clone3_asm.o \
		$(USER_LINUX_COMPAT_LIB) -o $@
	@echo "✓ Native Linux clone3 thread test binary: $@"

$(BUILD_DIR)/tests/linux_epoll_et.hax: tests/linux_epoll_et.c $(USER_LIBC_OBJS) $(USER_LINUX_COMPAT_LIB) | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -c $(USER_CFLAGS) $< -o $(BUILD_DIR)/tests/linux_epoll_et.o
	$(LD) $(USER_LDFLAGS) $(USER_LIBC_OBJS) $(BUILD_DIR)/tests/linux_epoll_et.o $(USER_LINUX_COMPAT_LIB) -o $@
	@echo "✓ Linux epoll edge/one-shot test binary: $@"

$(BUILD_DIR)/tests/linux_inotify.hax: tests/linux_inotify.c $(USER_LIBC_OBJS) $(USER_LINUX_COMPAT_LIB) | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -c $(USER_CFLAGS) $< -o $(BUILD_DIR)/tests/linux_inotify.o
	$(LD) $(USER_LDFLAGS) $(USER_LIBC_OBJS) $(BUILD_DIR)/tests/linux_inotify.o $(USER_LINUX_COMPAT_LIB) -o $@
	@echo "✓ Native Linux inotify ABI test binary: $@"

$(BUILD_DIR)/tests/linux_syscall.hax: tests/linux_syscall.asm | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(AS) $(ASFLAGS) $< -o $(BUILD_DIR)/tests/linux_syscall.o
	$(LD) -m elf_x86_64 -static -nostdlib -e _start \
		-Ttext 0x0000001001000000 $(BUILD_DIR)/tests/linux_syscall.o -o $@
	@echo "✓ Native Linux syscall ELF: $@"

$(BUILD_DIR)/tests/linux_pie.hax: tests/linux_syscall.asm | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(AS) $(ASFLAGS) $< -o $(BUILD_DIR)/tests/linux_pie.o
	$(LD) -m elf_x86_64 -pie --no-dynamic-linker -static -nostdlib \
		-e _start -z max-page-size=0x1000 \
		$(BUILD_DIR)/tests/linux_pie.o -o $@
	@echo "✓ Native Linux static PIE: $@"

$(BUILD_DIR)/tests/linux_interp.hax: tests/linux_interp.asm | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(AS) $(ASFLAGS) $< -o $(BUILD_DIR)/tests/linux_interp.o
	$(LD) -m elf_x86_64 -shared -nostdlib -e _start \
		-z max-page-size=0x1000 $(BUILD_DIR)/tests/linux_interp.o -o $@
	@echo "✓ Native Linux PT_INTERP test loader: $@"

$(BUILD_DIR)/tests/linux_dynamic.hax: tests/linux_dynamic.asm \
		$(BUILD_DIR)/tests/linux_interp.hax | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(AS) $(ASFLAGS) $< -o $(BUILD_DIR)/tests/linux_dynamic.o
	$(LD) -m elf_x86_64 -pie -nostdlib -e _start \
		--dynamic-linker /linux_interp -z max-page-size=0x1000 \
		$(BUILD_DIR)/tests/linux_dynamic.o -o $@
	@echo "✓ Native Linux PT_INTERP executable: $@"

$(BUILD_DIR)/tests/linux_musl.hax: tests/linux_musl.c | $(BUILD_DIR)
	@test -n "$(HBOS_MUSL_SYSROOT)" || \
		{ echo "HBOS_MUSL_SYSROOT is required" >&2; exit 2; }
	@mkdir -p $(@D)
	$(CC) -fPIE -nostdinc \
		-isystem "$(HBOS_MUSL_SYSROOT)/usr/include/x86_64-linux-musl" \
		-c $< -o $(BUILD_DIR)/tests/linux_musl.o
	$(LD) -m elf_x86_64 -pie \
		--dynamic-linker /lib/ld-musl-x86_64.so.1 -e _start \
		-z max-page-size=0x1000 \
		"$(HBOS_MUSL_SYSROOT)/usr/lib/x86_64-linux-musl/Scrt1.o" \
		"$(HBOS_MUSL_SYSROOT)/usr/lib/x86_64-linux-musl/crti.o" \
		$(BUILD_DIR)/tests/linux_musl.o \
		-L"$(HBOS_MUSL_SYSROOT)/usr/lib/x86_64-linux-musl" -lc \
		"$(HBOS_MUSL_SYSROOT)/usr/lib/x86_64-linux-musl/crtn.o" -o $@
	@test "$$(stat -c %s $@)" -gt 524288 || \
		{ echo "musl streaming exec test must exceed 512 KiB" >&2; exit 2; }
	@echo "✓ Native dynamically linked musl executable: $@"

$(BUILD_DIR)/tests/linux_musl_pthread.hax: tests/linux_musl_pthread.c | $(BUILD_DIR)
	@test -n "$(HBOS_MUSL_SYSROOT)" || \
		{ echo "HBOS_MUSL_SYSROOT is required" >&2; exit 2; }
	@mkdir -p $(@D)
	$(CC) -fPIE -nostdinc \
		-isystem "$(HBOS_MUSL_SYSROOT)/usr/include/x86_64-linux-musl" \
		-c $< -o $(BUILD_DIR)/tests/linux_musl_pthread.o
	$(LD) -m elf_x86_64 -pie \
		--dynamic-linker /lib/ld-musl-x86_64.so.1 -e _start \
		-z max-page-size=0x1000 \
		"$(HBOS_MUSL_SYSROOT)/usr/lib/x86_64-linux-musl/Scrt1.o" \
		"$(HBOS_MUSL_SYSROOT)/usr/lib/x86_64-linux-musl/crti.o" \
		$(BUILD_DIR)/tests/linux_musl_pthread.o \
		-L"$(HBOS_MUSL_SYSROOT)/usr/lib/x86_64-linux-musl" -lc \
		"$(HBOS_MUSL_SYSROOT)/usr/lib/x86_64-linux-musl/crtn.o" -o $@
	@echo "✓ Native dynamically linked musl pthread executable: $@"

$(BUILD_DIR)/tests/linux_musl_loader.hax: | $(BUILD_DIR)
	@test -n "$(HBOS_MUSL_SYSROOT)" || \
		{ echo "HBOS_MUSL_SYSROOT is required" >&2; exit 2; }
	cp "$(HBOS_MUSL_SYSROOT)/usr/lib/x86_64-linux-musl/libc.so" $@
	@echo "✓ Native musl PT_INTERP/libc image: $@"

$(BUILD_DIR)/tests/linux_musl_stream.hax: tests/linux_musl_stream.asm | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(AS) $(ASFLAGS) $< -o $(BUILD_DIR)/tests/linux_musl_stream.o
	$(LD) -m elf_x86_64 -static -nostdlib -e _start \
		-Ttext 0x0000001002000000 \
		$(BUILD_DIR)/tests/linux_musl_stream.o -o $@
	@echo "✓ Linux streaming execve launcher: $@"

$(BUILD_DIR)/tests/linux_glibc.hax: tests/linux_glibc.c | $(BUILD_DIR)
	@test -n "$(HBOS_GLIBC_LIBDIR)" || \
		{ echo "HBOS_GLIBC_LIBDIR is required" >&2; exit 2; }
	@mkdir -p $(@D)
	$(CC) -fPIE -pie -pthread -Wl,-z,max-page-size=0x1000 \
		-Wl,--dynamic-linker=/lib64/ld-linux-x86-64.so.2 $< -o $@
	@echo "✓ Native dynamically linked glibc executable: $@"

$(BUILD_DIR)/tests/linux_glibc_loader.hax: | $(BUILD_DIR)
	@test -f "$(HBOS_GLIBC_LIBDIR)/ld-linux-x86-64.so.2" || \
		{ echo "glibc loader not found in HBOS_GLIBC_LIBDIR" >&2; exit 2; }
	cp "$(HBOS_GLIBC_LIBDIR)/ld-linux-x86-64.so.2" $@
	@echo "✓ Native glibc PT_INTERP image: $@"

$(BUILD_DIR)/tests/linux_glibc_libc.hax: | $(BUILD_DIR)
	@test -f "$(HBOS_GLIBC_LIBDIR)/libc.so.6" || \
		{ echo "glibc libc.so.6 not found in HBOS_GLIBC_LIBDIR" >&2; exit 2; }
	cp "$(HBOS_GLIBC_LIBDIR)/libc.so.6" $@
	@echo "✓ Native glibc libc image: $@"

# ── glibc 运行时补充库 ─────────────────────────────────────────────────
# 只种 libc.so.6 不够：Debian 的 libglib-2.0 / Chromium 的 DT_NEEDED 里还有
# libm.so.6、libpthread.so.0、libdl.so.2、librt.so.1、libresolv.so.2 等
# （glibc 2.34 起 pthread/dl 已并入 libc，但 soname 依赖仍然存在）。
# 它们都在 libc6 包里，这里按"内核自带最小 glibc 运行时"一并种进 /lib64。
GLIBC_EXTRA_HAX := $(BUILD_DIR)/tests/linux_glibc_libm.hax \
	$(BUILD_DIR)/tests/linux_glibc_libpthread.hax \
	$(BUILD_DIR)/tests/linux_glibc_libdl.hax \
	$(BUILD_DIR)/tests/linux_glibc_librt.hax \
	$(BUILD_DIR)/tests/linux_glibc_libresolv.hax \
	$(BUILD_DIR)/tests/linux_glibc_libutil.hax \
	$(BUILD_DIR)/tests/linux_glibc_libgcc_s.hax

# 七个补充库逐个 cp：名字即 genhax 的 blob 名（无 .haxmeta 时取文件名）。
# 前置目录必须是 $(BUILD_DIR)/tests，不能只依赖 $(BUILD_DIR)——新建
# build-nogui/ 时 tests/ 不存在，cp 会直接失败。
$(BUILD_DIR)/tests/linux_glibc_libm.hax: | $(BUILD_DIR)/tests
	@test -f "$(HBOS_GLIBC_LIBDIR)/libm.so.6" || \
		{ echo "glibc libm.so.6 not found" >&2; exit 2; }
	cp "$(HBOS_GLIBC_LIBDIR)/libm.so.6" $@
	@echo "✓ Native glibc runtime lib: libm.so.6"

$(BUILD_DIR)/tests:
	@mkdir -p $@

$(BUILD_DIR)/tests/linux_glibc_libpthread.hax: | $(BUILD_DIR)
	@test -f "$(HBOS_GLIBC_LIBDIR)/libpthread.so.0" || \
		{ echo "glibc libpthread.so.0 not found" >&2; exit 2; }
	cp "$(HBOS_GLIBC_LIBDIR)/libpthread.so.0" $@
	@echo "✓ Native glibc runtime lib: libpthread.so.0"

$(BUILD_DIR)/tests/linux_glibc_libdl.hax: | $(BUILD_DIR)
	@test -f "$(HBOS_GLIBC_LIBDIR)/libdl.so.2" || \
		{ echo "glibc libdl.so.2 not found" >&2; exit 2; }
	cp "$(HBOS_GLIBC_LIBDIR)/libdl.so.2" $@
	@echo "✓ Native glibc runtime lib: libdl.so.2"

$(BUILD_DIR)/tests/linux_glibc_librt.hax: | $(BUILD_DIR)
	@test -f "$(HBOS_GLIBC_LIBDIR)/librt.so.1" || \
		{ echo "glibc librt.so.1 not found" >&2; exit 2; }
	cp "$(HBOS_GLIBC_LIBDIR)/librt.so.1" $@
	@echo "✓ Native glibc runtime lib: librt.so.1"

$(BUILD_DIR)/tests/linux_glibc_libresolv.hax: | $(BUILD_DIR)
	@test -f "$(HBOS_GLIBC_LIBDIR)/libresolv.so.2" || \
		{ echo "glibc libresolv.so.2 not found" >&2; exit 2; }
	cp "$(HBOS_GLIBC_LIBDIR)/libresolv.so.2" $@
	@echo "✓ Native glibc runtime lib: libresolv.so.2"

$(BUILD_DIR)/tests/linux_glibc_libutil.hax: | $(BUILD_DIR)
	@test -f "$(HBOS_GLIBC_LIBDIR)/libutil.so.1" || \
		{ echo "glibc libutil.so.1 not found" >&2; exit 2; }
	cp "$(HBOS_GLIBC_LIBDIR)/libutil.so.1" $@
	@echo "✓ Native glibc runtime lib: libutil.so.1"

$(BUILD_DIR)/tests/linux_glibc_libgcc_s.hax: | $(BUILD_DIR)
	@test -f "$(HBOS_GLIBC_LIBDIR)/libgcc_s.so.1" || \
		{ echo "libgcc_s.so.1 not found" >&2; exit 2; }
	cp "$(HBOS_GLIBC_LIBDIR)/libgcc_s.so.1" $@
	@echo "✓ Native glibc runtime lib: libgcc_s.so.1"

# 追加到内核嵌入清单（此处晚于 HAX_ALL_BINS 的初始赋值、早于 genhax 规则）
HAX_ALL_BINS += $(GLIBC_EXTRA_HAX)

$(BUILD_DIR)/tests/linux_abi.hax: tests/linux_abi.asm | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(AS) $(ASFLAGS) $< -o $(BUILD_DIR)/tests/linux_abi.o
	$(LD) -m elf_x86_64 -pie --no-dynamic-linker -static -nostdlib \
		-e _start -z max-page-size=0x1000 \
		$(BUILD_DIR)/tests/linux_abi.o -o $@
	@echo "✓ Native Linux structure/vector ABI test: $@"

$(BUILD_DIR)/tests/linux_signal.hax: tests/linux_signal.asm | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(AS) $(ASFLAGS) $< -o $(BUILD_DIR)/tests/linux_signal.o
	$(LD) -m elf_x86_64 -pie --no-dynamic-linker -static -nostdlib \
		-e _start -z max-page-size=0x1000 \
		$(BUILD_DIR)/tests/linux_signal.o -o $@
	@echo "✓ Native Linux ring3 signal/rt_sigreturn test: $@"

$(BUILD_DIR)/tests/linux_signal_siginfo.hax: tests/linux_signal_siginfo.asm | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(AS) $(ASFLAGS) $< -o $(BUILD_DIR)/tests/linux_signal_siginfo.o
	$(LD) -m elf_x86_64 -pie --no-dynamic-linker -static -nostdlib \
		-e _start -z max-page-size=0x1000 \
		$(BUILD_DIR)/tests/linux_signal_siginfo.o -o $@
	@echo "✓ Native Linux SA_SIGINFO/ucontext/sigaltstack/nesting test: $@"

$(BUILD_DIR)/tests/linux_mprotect.hax: tests/linux_mprotect.asm | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(AS) $(ASFLAGS) $< -o $(BUILD_DIR)/tests/linux_mprotect.o
	$(LD) -m elf_x86_64 -pie --no-dynamic-linker -static -nostdlib \
		-e _start -z max-page-size=0x1000 \
		$(BUILD_DIR)/tests/linux_mprotect.o -o $@
	@echo "✓ Native Linux mmap/mprotect W^X test: $@"

$(BUILD_DIR)/tests/linux_mmap_reclaim.hax: tests/linux_mmap_reclaim.asm | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(AS) $(ASFLAGS) $< -o $(BUILD_DIR)/tests/linux_mmap_reclaim.o
	$(LD) -m elf_x86_64 -pie --no-dynamic-linker -static -nostdlib \
		-e _start -z max-page-size=0x1000 \
		$(BUILD_DIR)/tests/linux_mmap_reclaim.o -o $@
	@echo "✓ Native Linux mmap reclamation/VMA split test: $@"

$(BUILD_DIR)/tests/linux_file_mmap.hax: tests/linux_file_mmap.asm | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(AS) $(ASFLAGS) $< -o $(BUILD_DIR)/tests/linux_file_mmap.o
	$(LD) -m elf_x86_64 -pie --no-dynamic-linker -static -nostdlib \
		-e _start -z max-page-size=0x1000 \
		$(BUILD_DIR)/tests/linux_file_mmap.o -o $@
	@echo "✓ Native Linux regular-file mmap test: $@"

$(BUILD_DIR)/tests/linux_process_abi.hax: tests/linux_process_abi.asm | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(AS) $(ASFLAGS) $< -o $(BUILD_DIR)/tests/linux_process_abi.o
	$(LD) -m elf_x86_64 -pie --no-dynamic-linker -static -nostdlib \
		-e _start -z max-page-size=0x1000 \
		$(BUILD_DIR)/tests/linux_process_abi.o -o $@
	@echo "✓ Native Linux process/resource ABI test: $@"

$(BUILD_DIR)/tests/linux_dlopen_lib.hax: tests/linux_dlopen_lib.c | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -c -m64 -fPIC -ffreestanding -fno-stack-protector -O2 \
		-Wall -Wextra $< -o $(BUILD_DIR)/tests/linux_dlopen_lib.o
	$(LD) -m elf_x86_64 -shared -nostdlib --hash-style=gnu \
		-z max-page-size=0x1000 \
		$(BUILD_DIR)/tests/linux_dlopen_lib.o -o $@
	@test "$$(stat -c %s $@)" -gt 524288 || \
		{ echo "dlopen streaming test must exceed 512 KiB" >&2; exit 2; }
	@echo "✓ Large streaming dlopen library: $@"

$(BUILD_DIR)/tests/linux_dlopen.hax: tests/linux_dlopen.c \
		$(USER_LIBC_OBJS) | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -c $(USER_CFLAGS) $< -o $(BUILD_DIR)/tests/linux_dlopen.o
	$(LD) $(USER_LDFLAGS) $(USER_LIBC_OBJS) \
		$(BUILD_DIR)/tests/linux_dlopen.o -o $@
	@echo "✓ Streaming dlopen caller: $@"

$(BUILD_DIR)/tests/linux_dlopen_dep_leaf.hax: tests/linux_dlopen_dep_leaf.c \
		tests/linux_dlopen_dep_leaf.map | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -c -m64 -fPIC -ffreestanding -fno-stack-protector -O2 \
		-Wall -Wextra $< -o $(BUILD_DIR)/tests/linux_dlopen_dep_leaf.o
	$(LD) -m elf_x86_64 -shared -nostdlib --hash-style=gnu \
		-soname liblinux_dep_leaf.so -init hbos_leaf_dt_init \
		-fini hbos_leaf_dt_fini -z max-page-size=0x1000 \
		--version-script=tests/linux_dlopen_dep_leaf.map \
		$(BUILD_DIR)/tests/linux_dlopen_dep_leaf.o -o $@
	@echo "✓ DT_NEEDED leaf library: $@"

$(BUILD_DIR)/tests/linux_dlopen_dep_root.hax: tests/linux_dlopen_dep_root.c \
		$(BUILD_DIR)/tests/linux_dlopen_dep_leaf.hax | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -c -m64 -fPIC -ffreestanding -fno-stack-protector -O2 \
		-Wall -Wextra $< -o $(BUILD_DIR)/tests/linux_dlopen_dep_root.o
	$(LD) -m elf_x86_64 -shared -nostdlib --hash-style=gnu --no-as-needed \
		-soname liblinux_dep_root.so -init hbos_root_dt_init \
		-fini hbos_root_dt_fini -z max-page-size=0x1000 \
		$(BUILD_DIR)/tests/linux_dlopen_dep_root.o \
		-L$(BUILD_DIR)/tests -l:linux_dlopen_dep_leaf.hax -o $@
	@echo "✓ DT_NEEDED root library: $@"

$(BUILD_DIR)/tests/linux_dlopen_deps.hax: tests/linux_dlopen_deps.c \
		$(USER_LIBC_OBJS) $(USER_LINUX_COMPAT_LIB) \
		$(BUILD_DIR)/tests/linux_dlopen_dep_root.hax | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -c $(USER_CFLAGS) $< -o $(BUILD_DIR)/tests/linux_dlopen_deps.o
	$(LD) $(USER_LDFLAGS) $(USER_LIBC_OBJS) \
		$(BUILD_DIR)/tests/linux_dlopen_deps.o $(USER_LINUX_COMPAT_LIB) -o $@
	@echo "✓ DT_NEEDED dependency graph caller: $@"

USER_PROG_SRCS = $(wildcard $(USER_PROG_DIR)/*.c)
USER_PROG_BINS = $(USER_PROG_SRCS:$(USER_PROG_DIR)/%.c=$(USER_BUILD_DIR)/%.elf)

$(BUILD_DIR)/user/libc/%.o: $(SRC_USER_DIR)/libc/%.c | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -c $(USER_CFLAGS) $< -o $@

$(BUILD_DIR)/user/libc/setjmp.o: $(SRC_USER_DIR)/libc/setjmp.asm | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(AS) $(ASFLAGS) $< -o $@

$(USER_BUILD_DIR)/%.elf: $(USER_PROG_DIR)/%.c $(USER_LIBC_OBJS) | $(BUILD_DIR)
	@mkdir -p $(@D) $(BUILD_DIR)/user/progs
	$(CC) -c $(USER_CFLAGS) $< -o $(BUILD_DIR)/user/progs/$*.o
	$(LD) $(USER_LDFLAGS) $(USER_LIBC_OBJS) $(BUILD_DIR)/user/progs/$*.o -o $@
	@echo "✓ user prog: $@"

user-progs: $(USER_PROG_BINS)
	@echo "✓ All user programs built"

user-progs-clean:
	rm -rf $(USER_BUILD_DIR) $(BUILD_DIR)/user
	@echo "✓ User programs cleaned"

# ── HAX 应用构建规则 ───────────────────────────────────────────────
# 已模块化迁移至 HAX-Compile 仓库（mk/hax-apps.mk，上方 include 引入）：
# 单文件 / 多文件 / 独立库编译、deps 库依赖、app/<name>.png 内嵌图标。

# ── TinyCC (vendored third_party/tinycc) — see that dir's README.md ────
# Builds as a single translation unit (tcc.c #includes everything else,
# TinyCC's own default "ONE_SOURCE" unity build) using HBOS's normal user
# libc/crt0/user.ld, exactly like any other single-file .hax app — except
# it needs real SSE2 (own float constant folding) instead of the
# -mno-{80387,mmx,sse,sse2} every other .hax app builds with. See
# third_party/tinycc/README.md for why, and the known FPU-context-switch
# risk that trade-off carries.
# ── quickjs (vendored third_party/quickjs) + musl libm subset ──────
# The `js` command evaluates scripts at ring3 (used by the compat smoke
# suite).  quickjs and the musl-math double-precision files need real SSE2
# like TinyCC (see the TCC_CFLAGS comment below for the FPU trade-off);
# the rest of the .hax apps build with -mno-* via USER_CFLAGS.
QJS_DIR = third_party/quickjs
MUSL_MATH_DIR = third_party/musl-math
QJS_CFLAGS = -m64 -mcmodel=large -ffreestanding -fno-stack-protector -fno-pic -fno-pie \
             -mno-red-zone -O2 -Wall -Wextra -MMD -MP \
             -I$(SRC_USER_DIR)/libc -I$(QJS_DIR) -I$(MUSL_MATH_DIR) \
             -I$(BUILD_DIR)/quickjs \
             -DCONFIG_VERSION=\"QuickJS-HBOS\"

QJS_CORE_SRCS = $(QJS_DIR)/quickjs.c $(QJS_DIR)/libregexp.c \
	$(QJS_DIR)/libunicode.c $(QJS_DIR)/dtoa.c $(QJS_DIR)/cutils.c
MUSL_MATH_SRCS = $(wildcard $(MUSL_MATH_DIR)/*.c)

-include $(QJS_CORE_SRCS:$(QJS_DIR)/%.c=$(BUILD_DIR)/quickjs/%.d)
-include $(MUSL_MATH_SRCS:$(MUSL_MATH_DIR)/%.c=$(BUILD_DIR)/quickjs/math/%.d)
-include $(BUILD_DIR)/quickjs/hbos_js.d

$(BUILD_DIR)/quickjs/%.o: $(QJS_DIR)/%.c | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -c $(QJS_CFLAGS) $< -o $@

$(BUILD_DIR)/quickjs/math/%.o: $(MUSL_MATH_DIR)/%.c | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -c $(QJS_CFLAGS) -Wno-overflow -Wno-parentheses -Wno-sign-compare \
		$< -o $@

# hbos_dom.js（DOM 平台）构建期转成 C 字符串嵌入 hbos_js.c
$(BUILD_DIR)/quickjs/hbos_dom_inc.h: tools/genjsheader.py $(QJS_DIR)/hbos_dom.js | $(BUILD_DIR)
	@mkdir -p $(@D)
	python3 tools/genjsheader.py $(QJS_DIR)/hbos_dom.js $@

$(BUILD_DIR)/quickjs/hbos_js.o: $(QJS_DIR)/hbos_js.c $(BUILD_DIR)/quickjs/hbos_dom_inc.h | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -c $(QJS_CFLAGS) $< -o $@

QJS_OBJS = $(QJS_CORE_SRCS:$(QJS_DIR)/%.c=$(BUILD_DIR)/quickjs/%.o) \
	$(MUSL_MATH_SRCS:$(MUSL_MATH_DIR)/%.c=$(BUILD_DIR)/quickjs/math/%.o) \
	$(BUILD_DIR)/quickjs/hbos_js.o

$(BUILD_DIR)/app/js.hax: $(QJS_OBJS) $(USER_LIBC_OBJS) | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(LD) $(USER_LDFLAGS) $(USER_LIBC_OBJS) $(QJS_OBJS) -o $@
	@echo "✓ hax app: $@ (quickjs)"

TCC_DIR = third_party/tinycc
TCC_CFLAGS = -m64 -mcmodel=large -ffreestanding -fno-stack-protector -fno-pic -fno-pie \
             -mno-red-zone -O2 -Wall -MMD -MP \
             -I$(SRC_USER_DIR)/libc -I$(SRC_USER_DIR) -I$(TCC_DIR)

# tcc.c #includes everything else in $(TCC_DIR) as one unity-build translation
# unit (see third_party/tinycc/README.md) — -MMD/-MP (like the kernel's own
# C_SRCS) tracks that whole chain so editing e.g. tccelf.c or libtcc.c
# correctly forces a rebuild, not just editing tcc.c itself.
-include $(BUILD_DIR)/app/tcc.d

$(BUILD_DIR)/app/tcc.hax: $(TCC_DIR)/tcc.c $(USER_LIBC_OBJS) | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -c $(TCC_CFLAGS) $< -o $(BUILD_DIR)/app/tcc.o
	$(LD) $(USER_LDFLAGS) $(USER_LIBC_OBJS) $(BUILD_DIR)/app/tcc.o -o $@
	@echo "✓ hax app: $@ (tcc)"

# TinyCC-compiled user programs link against this (crt0 + all of HBOS's own
# libc, combined into one relocatable object) — see tcc.c's HBOS patch
# ("auto-link our own crt0+libc runtime bundle") and
# src/tools/tcc_runtime_seed.c (writes it into ramfs at boot).
$(BUILD_DIR)/tcc/hbos_runtime.o: $(USER_LIBC_OBJS) | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(LD) -r $(USER_LIBC_OBJS) -o $@

# ── Vendored BusyBox applets (third_party/busybox) — see that dir's
# README.md. Each applet is its own standalone .hax (one main() shim
# `#include`-ing the mostly-unmodified upstream applet .c file), not a
# multi-call binary — see README.md "Why one .hax per applet". Unlike tcc.c,
# these need no SSE2, so they build with the normal HAX_CFLAGS-equivalent
# flags (-mno-80387/mmx/sse/sse2), just with third_party/busybox on the
# include path instead of app/include.
BUSYBOX_DIR = third_party/busybox
BUSYBOX_CFLAGS = $(USER_CFLAGS) -MMD -MP -I$(BUSYBOX_DIR)
BUSYBOX_APPLETS = true false echo pwd mkdir wc head cat rm cp mv dirname basename touch which whoami ls

-include $(BUSYBOX_APPLETS:%=$(BUILD_DIR)/app/%.d)
-include $(BUILD_DIR)/busybox/libbb_shim.d

# Small hand-written libbb.h helper implementations (libbb_shim.c) — linked
# into every applet; unused symbols just go unreferenced (same reasoning as
# linking the full USER_LIBC_OBJS into every plain .hax app regardless of
# what each one actually calls).
$(BUILD_DIR)/busybox/libbb_shim.o: $(BUSYBOX_DIR)/libbb_shim.c | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(CC) -c $(BUSYBOX_CFLAGS) $< -o $@

define BUSYBOX_APPLET_RULE
$(BUILD_DIR)/app/$(1).hax: $(BUSYBOX_DIR)/entry_$(1).c $(USER_LIBC_OBJS) $(BUILD_DIR)/busybox/libbb_shim.o | $$(BUILD_DIR)
	@mkdir -p $$(@D)
	$$(CC) -c $$(BUSYBOX_CFLAGS) $$< -o $(BUILD_DIR)/app/$(1).o
	$$(LD) $$(USER_LDFLAGS) $$(USER_LIBC_OBJS) $(BUILD_DIR)/busybox/libbb_shim.o $(BUILD_DIR)/app/$(1).o -o $$@
	@echo "✓ hax app: $$@ (busybox $(1))"
endef
$(foreach applet,$(BUSYBOX_APPLETS),$(eval $(call BUSYBOX_APPLET_RULE,$(applet))))

BUSYBOX_HAX = $(BUSYBOX_APPLETS:%=$(BUILD_DIR)/app/%.hax)

include mk/hpt.mk

# 生成清单与 blob（grouped target：一次调用产出两者，GNU Make >= 4.3）
$(HAX_MODE_STAMP): | $(BUILD_DIR)
	@rm -f $(BUILD_DIR)/.hax-mode-0 $(BUILD_DIR)/.hax-mode-1
	@touch $@

$(HAX_BLOB) $(HAX_MANIFEST) &: $(HAX_ALL_BINS) $(HAX_COMPILE_DIR)/tools/genhax.py $(HAX_MODE_STAMP) | $(BUILD_DIR)
	python3 $(HAX_COMPILE_DIR)/tools/genhax.py --blob $(HAX_BLOB) --manifest $(HAX_MANIFEST) $(HAX_ALL_BINS)

# 编译生成的清单 C（位于 build/，需显式规则）
$(BUILD_DIR)/hax_manifest.o: $(HAX_MANIFEST) | $(BUILD_DIR)
	$(CC) -c $(CFLAGS) $< -o $@

# 汇编 incbin blob —— blob 变化时必须重新汇编（普通先决条件）
# hax_blob 未压缩时 2.8 MB，压到约 41%（zlib）。运行时由 hax.c 用
# blob_unpack() 解压一次（种子阶段在 pmm_init 之后，内存可用）。
HAX_BLOB_PACKED = $(BUILD_DIR)/hax_blob.pack
$(HAX_BLOB_PACKED): $(HAX_BLOB) tools/pack_blob.py
	@python3 tools/pack_blob.py $(HAX_BLOB) $@

$(BUILD_DIR)/user/hax_blob.o: $(SRC_USER_DIR)/hax_blob.asm $(HAX_BLOB_PACKED) | $(BUILD_DIR)
	@mkdir -p $(@D)
	$(AS) $(ASFLAGS) $< -o $@

.PHONY: hax-apps
hax-apps: $(HAX_ALL_BINS)
	@echo "✓ All .hax apps built: $(HAX_ALL_BINS)"

# 由 HTML 源经 WeasyPrint 生成紧凑、省油墨的应用开发手册 PDF
.PHONY: hax-doc
hax-doc: docs/wiki/HBOS_HAX_API.html tools/genpdf.py
	$(PDF_PYTHON) tools/genpdf.py docs/wiki/HBOS_HAX_API.html -o HBOS_HAX_API.pdf
	@echo "✓ 应用开发手册: HBOS_HAX_API.pdf"

# ── HBFS file injection ──────────────────────────────────────────
# Copy a file into a standalone HBFS image:  make hbfs-copy DISK=build/hbos_disk.img FILE=hello.c
hbfs-copy:
	@test -n "$(FILE)" || { echo "Usage: make hbfs-copy DISK=<image> FILE=<file> [NAME=remote_name]"; exit 1; }
	python3 tools/hbfs-copy.py $(DISK) $(FILE) $(NAME)

# Copy a file into the installed disk image:  make hbfs-install FILE=hello.c
hbfs-install: $(INSTALL_IMG_BIOS)
	python3 tools/hbfs-copy.py $(INSTALL_IMG_BIOS) $(FILE) $(NAME)

# List files in installed disk image:  make hbfs-list
hbfs-list: $(INSTALL_IMG_BIOS)
	python3 tools/hbfs-copy.py $(INSTALL_IMG_BIOS) --list

# Create standalone HBFS data disk:  make hbfs-disk
hbfs-disk: $(DISK_IMG)
$(DISK_IMG): tools/mkhbfs.py | $(BUILD_DIR)
	python3 tools/mkhbfs.py $@ --size-mib 32

# ── FAT32 file injection (beta5: new installs default to FAT32) ─────
# Unlike HBFS, FAT32 is a real, standard format -- no custom Python writer
# needed, `mtools`/`dosfstools` (already in README's apt dependency list)
# read/write it directly. OFFSET is the partition's byte offset on the
# image (LBA * 512); 1048576 = LBA 2048 = HBOS_DEFAULT_START_LBA in
# src/fs.c, i.e. the default auto-install range.
#   make fat32-copy DISK=build/hbos_disk.img FILE=hello.c [OFFSET=1048576]
fat32-copy:
	@test -n "$(FILE)" || { echo "Usage: make fat32-copy DISK=<image> FILE=<file> [OFFSET=1048576]"; exit 1; }
	mcopy -i "$(DISK)@@$(or $(OFFSET),1048576)" "$(FILE)" ::

# Copy a file into the installed disk image:  make fat32-install FILE=hello.c
fat32-install: $(INSTALL_IMG_BIOS)
	mcopy -i "$(INSTALL_IMG_BIOS)@@$(or $(OFFSET),1048576)" "$(FILE)" ::

# List files in installed disk image:  make fat32-list
fat32-list: $(INSTALL_IMG_BIOS)
	mdir -i "$(INSTALL_IMG_BIOS)@@$(or $(OFFSET),1048576)"

clean:
	rm -rf $(BUILD_DIR)
	@echo "✓ Cleaned"

# Auto-generated header dependencies (-MMD -MP in CFLAGS): without this, editing
# a shared header (e.g. gui_state.h) doesn't force recompilation of every .c
# that includes it, so a stale .o keeps the OLD struct layout while everything
# else uses the new one — silent memory corruption at runtime, not a build
# error. `-include` so a missing .d (first build) is skipped instead of failing.
-include $(C_OBJS:.o=.d)
# 多结构 HAX 应用的依赖文件（单文件在 build/app/*.d，多文件/库在子目录）
-include $(wildcard $(BUILD_DIR)/app/*.d) $(wildcard $(BUILD_DIR)/app/*/*.d)

.PHONY: fs-lookup-test
fs-lookup-test: | $(BUILD_DIR)
	$(CC) -O2 -Wall -Wextra -DHBOS_HOST_TEST -ffunction-sections -fdata-sections -Isrc \
		tests/host/test_fs_lookup.c -Wl,--gc-sections -o $(BUILD_DIR)/test_fs_lookup
	$(BUILD_DIR)/test_fs_lookup
