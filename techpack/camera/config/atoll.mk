# Settings for compiling atoll camera architecture

# Localized KCONFIG settings
CONFIG_SPECTRA_ISP      := y
CONFIG_SPECTRA_ICP      := y
CONFIG_SPECTRA_JPEG     := y
CONFIG_SPECTRA_LRME     := y
CONFIG_SPECTRA_SENSOR   := y
CONFIG_SPECTRA_CAMERA_IFE := y

# Flags to pass into C preprocessor
ccflags-y += -DCONFIG_SPECTRA_ISP=1
ccflags-y += -DCONFIG_SPECTRA_ICP=1
ccflags-y += -DCONFIG_SPECTRA_JPEG=1
ccflags-y += -DCONFIG_SPECTRA_LRME=1
ccflags-y += -DCONFIG_SPECTRA_SENSOR=1
ccflags-y += -DCONFIG_SPECTRA_CAMERA_IFE=1
