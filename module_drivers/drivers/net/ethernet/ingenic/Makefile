
####################################################
# Explanation for EXTRA_FLAGS
# -DDEBUG		     => Enable the debug trace for driver
# -DIPC_OFFLOAD		     => Enables the IP and TCP checksum offloading feature in HW (IPV4 only)
# -DENH_DESC		     => Enables Enhanced Descriptors
# -DENH_DESC_8W              => Enable Enhanced Descriptors of 8words or else Descriptor will be of 4words.
####################################################


#with the below flags enables Debug messages

#ccflags-y += -DDEBUG
#ccflags-y +=-DDEBUG -DIPC_OFFLOAD
#ccflags-y += -DDEBUG -DIPC_OFFLOAD
#ccflags-y += -DIPC_OFFLOAD


#Enhanced Descriptor
#ccflags-y += -DENH_DESC
#ccflags-y += -DENH_DESC -DIPC_OFFLOAD
ccflags-y += -DENH_DESC -DENH_DESC_8W
#ccflags-y += -DDEBUG -DENH_DESC -DENH_DESC_8W
#ccflags-y += -DDEBUG -DENH_DESC -DENH_DESC_8W -DIPC_OFFLOAD
#ccflags-y += -DENH_DESC -DENH_DESC_8W -DIPC_OFFLOAD
#ccflags-y += -DENH_DESC -DENH_DESC_8W -DAVB_SUPPORT  -DDEBUG
#ccflags-y += -DENH_DESC -DENH_DESC_8W -DAVB_SUPPORT
#ccflags-y += -DENH_DESC -DENH_DESC_8W

obj-$(CONFIG_INGENIC_MAC) += mac.o
mac-objs := synopGMAC_plat.o synopGMAC_Dev.o ethtool.o ingenic_mac.o
