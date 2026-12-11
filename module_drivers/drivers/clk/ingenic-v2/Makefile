
ifdef CONFIG_CLK_X2000
	ccflags-y += -DCLK_PLL_V1
	CLK_PLL_V1 := y
endif
ifdef CONFIG_CLK_X2100
	ccflags-y += -DCLK_PLL_V1
	CLK_PLL_V1 := y
endif
ifdef CONFIG_CLK_M300
	ccflags-y += -DCLK_PLL_V1
	CLK_PLL_V1 := y
endif
ifdef CONFIG_CLK_X1600
	ccflags-y += -DCLK_PLL_V2
	CLK_PLL_V2 := y
endif
ifdef CONFIG_CLK_X2500
	ccflags-y += -DCLK_PLL_V2
	CLK_PLL_V2 := y
endif
ifdef CONFIG_CLK_X2600
	ccflags-y += -DCLK_PLL_V2
	CLK_PLL_V2 := y
endif
ifdef CONFIG_CLK_AD100
	ccflags-y += -DCLK_PLL_V2
	CLK_PLL_V2 := y
endif

obj-$(CONFIG_COMMON_CLK_INGENIC) += clk.o clk-div.o clk-bus.o power-gate.o
obj-$(CLK_PLL_V1) += clk-pll-v1.o
obj-$(CLK_PLL_V2) += clk-pll-v2.o


obj-$(CONFIG_CLK_X2000)		+= clk-x2000.o
obj-$(CONFIG_CLK_X2100)		+= clk-x2000.o
obj-$(CONFIG_CLK_M300)		+= clk-m300.o
obj-$(CONFIG_CLK_X1600)		+= clk-x1600.o
obj-$(CONFIG_CLK_X2500)		+= clk-x2500.o
obj-$(CONFIG_CLK_X2600)		+= clk-x2600.o
obj-$(CONFIG_CLK_AD100)		+= clk-ad100.o



