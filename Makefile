.PHONY: all kext app tool clean

all: kext app tool

kext:
	$(MAKE) -C kext all

app:
	$(MAKE) -C app all

tool:
	$(MAKE) -C tools/AcerBatteryForceTool all

clean:
	$(MAKE) -C kext clean
	$(MAKE) -C app clean
	$(MAKE) -C tools/AcerBatteryForceTool clean
