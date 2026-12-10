# Common HakiOS build settings for shared Snapdragon device targets
TARGET_ARCH := arm64
TARGET_IS_64_BIT := true
TARGET_KERNEL_SOURCE := kernel
TARGET_BOOTLOADER_OPENCORE := boot/opencore
TARGET_GRAPHICS_ENGINE := graphics/arcturus
BOARD_USES_OPENDUET := true
BOARD_OPENDUET_PAYLOAD_BASE := 0xF0000000
BOARD_DEFAULT_DEFCONFIG ?= qcom_generic
