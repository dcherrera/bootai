CC = x86_64-elf-gcc
LD = x86_64-elf-ld
OBJCOPY = x86_64-elf-objcopy

# Base flags: freestanding UEFI application (never ExitBootServices, SSE available)
# -mno-sse removed: UEFI guarantees SSE, needed for float/double in tensor ops
# -mf16c removed: F16C uses VEX/AVX encoding, UEFI doesn't enable AVX (causes #UD)
CFLAGS = -O3 -ftree-vectorize -msse4.2 \
         -ffreestanding -fno-builtin -mno-red-zone -fno-stack-protector \
         -fPIC -fshort-wchar \
         -Wall -Wextra -std=c11 \
         -I .

# -MMD -MP: each .o gets a .d listing the headers it read, so a header edit rebuilds it
CFLAGS += -MMD -MP

ifdef PROD
CFLAGS += -DPROD
endif

ifdef DEBUG_REMOTE
CFLAGS += -DDEBUG_REMOTE
endif

# Test builds only: lose the first N TX frames of each boot (test/qemu/rtl8139_boot.sh warmloop)
ifdef NET_FAULT_DROP_TX
CFLAGS += -DBA_NET_FAULT_DROP_TX=$(NET_FAULT_DROP_TX)
endif

# drivers/nvk80: the K80 driver, self-contained; efi/nvk80_efi.c is BootAI's side of it
NVK80_SRC = $(addprefix drivers/nvk80/, nv_pci.c nv_chip.c nv_clk.c nv_rom.c nv_map.c nv_cmd.c nv_falcon.c nv_fal_cmd.c nv_ring.c \
            nv_vbios.c nv_init.c nv_devinit.c nv_pgob.c nv_grctx.c nv_vram.c \
            nv_mem.c nv_mmu.c nv_fifo.c nv_fifo_cmd.c nv_ce.c nv_gr.c nv_grinit.c \
            nv_grinit_tab.c nv_kernel.c nv_kbin.c nv_compute.c nv_shim.c nv_pstate.c nv_reclock.c \
            nv_ramcfg.c nv_ram.c nv_ram_gddr5.c nv_ram_cmd.c)

# Phase 1: EFI layer only (console + input + memory)
EFI_SRC   = efi/main.c efi/console.c efi/input.c efi/efi_memory.c efi/reloc.c efi/install.c efi/net.c efi/net_diag.c efi/http_server.c efi/api.c efi/mgmt_api.c efi/drivers.c efi/wifi.c efi/mdns.c efi/ns_net.c efi/ns_arp.c efi/ns_ip.c efi/ns_udp.c efi/ns_dhcp.c efi/ns_tcp.c efi/ns_tcp_api.c efi/ns_snp.c efi/http_parse.c efi/http_fetch.c efi/ba_sha256.c efi/manifest.c efi/model_fetch.c efi/ba_ap.c iwn/iwn_pci.c iwn/iwn_hw.c iwn/iwn_dma.c iwn/iwn_fw.c iwn/iwn_scan.c iwn/iwn_crypto.c iwn/iwn_assoc.c iwn/iwn_eapol.c iwn/iwn_data.c iwn/iwn_ccmp.c iwn/iwn_snp.c e1000e/e1000e_hw.c rtl8111/rtl8111_hw.c rtl8111/rtl8111_ring.c rtl8111/rtl8111_cmd.c \
            $(NVK80_SRC) efi/nvk80_efi.c efi/gpu_matvec.c efi/gpu_qwen.c efi/gpu_qwen_cmd.c \
            efi/ssh_server.c efi/ba_reload.c efi/ba_entropy.c ssh/ba_ssh_transport.c ssh/ba_ssh_auth.c ssh/ba_ssh_channel.c \
            ssh/ba_ssh_wire.c ssh/ba_ssh_keys.c ssh/ba_chachapoly_ssh.c ssh/ba_drbg.c \
            efi/crypto/monocypher.c efi/crypto/monocypher-ed25519.c efi/crypto/ba_mlkem.c

# Phase 3: UEFI libc shim (malloc/printf via UEFI Boot Services)
LIBC_SRC  = efi/uefi_libc.c efi/ba_mem.c

# Ingot's stream decoder (third_party/ingot, vendored; see third_party/ingot/VENDORED.md):
# .ingot models decoded at load. Its libc comes from efi/ingot_compat + efi/ingot_libc.c.
INGOT_DIR = third_party/ingot/ingot
INGOT_SRC = $(addprefix $(INGOT_DIR)/, \
            core/ingot_error.c core/ingot_hash.c core/ingot_rans.c core/ingot_input.c \
            core/ingot_sha256.c core/ingot_parallel.c core/ingot_ggml.c core/ingot_safetensors.c \
            codec/ingot_block.c codec/ingot_tensor_codec.c codec/ingot_delta.c codec/ingot_plain.c \
            codec/ingot_match.c codec/ingot_predict.c codec/ingot_qtensor.c codec/ingot_fcoder.c \
            codec/ingot_blockdelta.c codec/ingot_kquant.c codec/ingot_kquant_fields.c codec/ingot_q8.c \
            codec/ingot_q8_given.c codec/ingot_q8grid.c codec/ingot_q8grid_search.c \
            container/ingot_stream.c container/ingot_base.c container/ingot_dirtail.c \
            container/ingot_header.c container/ingot_layout.c container/ingot_reader.c) \
            efi/ingot_libc.c model/ingot_decode.c
INGOT_CFLAGS = -Iefi/ingot_compat -Ithird_party/ingot

# Phase 4: Filesystem + Model + Tokenizer
FS_SRC    = efi/fs.c
MODEL_SRC = model/qwen2.c model/loader.c model/sampling.c \
            model/rope.c model/kv_cache.c model/st_to_btw.c
TOK_SRC   = tokenizer/bpe.c

# Phase 4 combined
PHASE4_SRC = $(FS_SRC) $(MODEL_SRC) $(TOK_SRC)

# Full build sources (future phases)
RWKVX_SRC  = model/rwkvx.c model/wkv7.c
TOOLS_SRC  = tools/tool_use.c tools/tools_fs.c tools/tools_net.c tools/tools_system.c
RWKV_TOK   = tokenizer/rwkv_tokenizer.c

ALL_SRC = $(EFI_SRC) $(LIBC_SRC) $(PHASE4_SRC) \
          $(RWKVX_SRC) $(TOOLS_SRC) $(RWKV_TOK) $(INGOT_SRC)
ALL_OBJ = $(ALL_SRC:.c=.o)

PHASE1_OBJ = $(EFI_SRC:.c=.o)
PHASE3_OBJ = $(EFI_SRC:.c=.o) $(LIBC_SRC:.c=.o)
PHASE4_OBJ = $(EFI_SRC:.c=.o) $(LIBC_SRC:.c=.o) $(PHASE4_SRC:.c=.o) $(INGOT_SRC:.c=.o)

# UEFI firmware for QEMU (built from EDK2 with NETWORK_IP4_ENABLE)
OVMF_CODE ?= ovmf-code.fd
OVMF_VARS ?= ovmf-vars.fd

# Targets
.PHONY: phase1 phase3 phase4 efi run run-prod clean usb img img-multi release test-iwn-crypto test-rtl8111 test-nvk80 check-nvk80-got test-check-relocs nvk80-fuc nvk80-nvinit test-nvk80-fuc nvk80-nvperf nvk80-kepas test-nvk80-kepas test-nvk80-fmath-full test-ns-snp test-ns-tcp test-ns-dhcp test-netfetch test-ingot test-qemu-netload test-qemu-rtl8139 test-qemu-load test-ssh-crypto test-ssh-session test-ssh-fwd test-ssh-openssh test-ssh test-ssh-drbg test-ssh-mlkem test-qemu-ssh test-qemu-reload test-qemu-gpu

# Model files (source paths)
MODEL_BTW ?= DownloadedModels/Qwen2.5-Coder-0.5B-Instruct/model.btw
MODEL_BTV ?= DownloadedModels/Qwen2.5-Coder-0.5B-Instruct/model.btv

# phase1/phase3: efi/main.c calls the model, tokenizer and ingot now, so these link with undefined
# symbols (PLT slots nothing fills) and check_relocs refuses them; use phase4 or efi.
phase1: PHASE3_OBJ = $(PHASE1_OBJ)
phase1: bootai.efi

phase3: bootai.efi

phase4: bootai-p4.efi

# Link at 0, convert to PE, then check_relocs: every relocation is one efi/reloc.c applies at entry.
# A failed check removes the image so the next make links again.
CHECK_RELOCS = build/tools/check_relocs
$(CHECK_RELOCS): test/host/relocs/check_relocs.c
	mkdir -p build/tools
	cc -std=c11 -Wall -Wextra -Werror -O1 -o $@ $<

define link_efi
$(LD) -T efi/uefi.lds -nostdlib -shared -Bsymbolic -o bootai.so $(filter %.o,$^)
$(OBJCOPY) -j .text -j .data -j .bss -j .dynamic -j .dynsym -j .rel \
           -j .rela -j .reloc \
           -O pei-x86-64 --subsystem efi-app \
           bootai.so $@
$(CHECK_RELOCS) bootai.so $@ $(filter %.o,$^) || { rm -f $@; exit 1; }
endef

# Phase 3 build (EFI + libc)
bootai.efi: $(PHASE3_OBJ) efi/uefi.lds $(CHECK_RELOCS)
	$(link_efi)

# Phase 4 build (+ filesystem + model + tokenizer)
bootai-p4.efi: $(PHASE4_OBJ) efi/uefi.lds $(CHECK_RELOCS)
	$(link_efi)

efi: all_bootai.efi

# `version` names the commit (rebuilt every time: one small file)
BA_COMMIT := $(shell git rev-parse --short HEAD 2>/dev/null)$(shell git diff --quiet HEAD 2>/dev/null || echo -dirty)
efi/ba_reload.o: CFLAGS += -DBA_BUILD_COMMIT='"$(or $(BA_COMMIT),unknown)"'
efi/ba_reload.o: .FORCE
.PHONY: .FORCE

all_bootai.efi: $(ALL_OBJ) efi/uefi.lds $(CHECK_RELOCS)
	$(link_efi)

# Default rule for EFI sources
%.o: %.c
	$(CC) $(CFLAGS) -c -o $@ $<

# Ingot sources see the compat libc headers, nothing else does
$(INGOT_SRC:.c=.o): %.o: %.c
	$(CC) $(CFLAGS) $(INGOT_CFLAGS) -c -o $@ $<

# uefi_libc.c uses only compiler-provided headers + efi.h — no JACLibc
efi/uefi_libc.o: efi/uefi_libc.c
	$(CC) $(CFLAGS) -c -o $@ $<

# Headers each object read (-MMD -MP): a header edit rebuilds every object that includes it
-include $(ALL_OBJ:.o=.d)

# check_relocs passes the real image and fails a deliberate bad relocation of each kind
test-check-relocs: $(ALL_OBJ) $(CHECK_RELOCS) test/host/relocs/bad_relocs.c
	OBJS="$(ALL_OBJ)" CC="$(CC)" CFLAGS="$(CFLAGS)" LD="$(LD)" OBJCOPY="$(OBJCOPY)" \
	    test/host/relocs/check_relocs_red.sh

# Create FAT32 disk image with EFI binary + model + vocab
# Size: model + vocab + 50MB headroom, rounded up to nearest MB
img: bootai-p4.efi
	@echo "Creating bootai.img..."
	@size=$$(( ($$(stat -f%z $(MODEL_BTW)) + $$(stat -f%z $(MODEL_BTV)) + 52428800) / 1048576 )); \
	dd if=/dev/zero of=bootai.img bs=1m count=$$size 2>/dev/null
	mformat -i bootai.img -F ::
	mmd -i bootai.img ::EFI ::EFI/BOOT ::rwkvos ::workspace ::drivers
	mcopy -i bootai.img bootai-p4.efi ::EFI/BOOT/BOOTX64.EFI
	mcopy -i bootai.img wifi.conf.template ::wifi.conf
	mcopy -i bootai.img $(MODEL_BTW) ::rwkvos/model.btw
	mcopy -i bootai.img $(MODEL_BTV) ::rwkvos/vocab.btv
	@echo "bootai.img ready ($$(ls -lh bootai.img | awk '{print $$5}'))"

# Multi-model disk image — multiple models in rwkvos/models/<name>/
# Usage: make img-multi
# Models are auto-discovered from MODELS variable or use defaults
MODELS_SMOL_BTW ?= ../models/base/SmolLM2-135M-Instruct/model.btw
MODELS_SMOL_BTV ?= ../models/base/SmolLM2-135M-Instruct/model.btv
MODELS_QWEN_BTW ?= DownloadedModels/Qwen2.5-Coder-3B-Instruct/model.btw
MODELS_QWEN_BTV ?= DownloadedModels/Qwen2.5-Coder-3B-Instruct/model.btv

img-multi: all_bootai.efi
	@echo "Creating multi-model bootai.img..."
	@size=0; \
	for f in $(MODELS_SMOL_BTW) $(MODELS_SMOL_BTV) $(MODELS_QWEN_BTW) $(MODELS_QWEN_BTV); do \
		if [ -f "$$f" ]; then size=$$(( $$size + $$(stat -f%z "$$f") )); fi; \
	done; \
	size=$$(( ($$size + 52428800) / 1048576 )); \
	dd if=/dev/zero of=bootai.img bs=1m count=$$size 2>/dev/null
	mformat -i bootai.img -F ::
	mmd -i bootai.img ::EFI ::EFI/BOOT ::rwkvos ::rwkvos/models ::workspace ::drivers
	mcopy -i bootai.img all_bootai.efi ::EFI/BOOT/BOOTX64.EFI
	mcopy -i bootai.img wifi.conf.template ::wifi.conf
	@if [ -f "$(MODELS_SMOL_BTW)" ]; then \
		echo "  Adding smollm-135m..."; \
		mmd -i bootai.img ::rwkvos/models/smollm-135m; \
		mcopy -i bootai.img $(MODELS_SMOL_BTW) ::rwkvos/models/smollm-135m/model.btw; \
		mcopy -i bootai.img $(MODELS_SMOL_BTV) ::rwkvos/models/smollm-135m/vocab.btv; \
	fi
	@if [ -f "$(MODELS_QWEN_BTW)" ]; then \
		echo "  Adding qwen25-coder-3b..."; \
		mmd -i bootai.img ::rwkvos/models/qwen25-coder-3b; \
		mcopy -i bootai.img $(MODELS_QWEN_BTW) ::rwkvos/models/qwen25-coder-3b/model.btw; \
		mcopy -i bootai.img $(MODELS_QWEN_BTV) ::rwkvos/models/qwen25-coder-3b/vocab.btv; \
	fi
	@echo "bootai.img ready ($$(ls -lh bootai.img | awk '{print $$5}'))"

# GPT release image — flashable with balenaEtcher or dd
# Creates a proper GPT disk with an EFI System Partition (ESP)
# Requires: brew install gptfdisk
release:
	$(MAKE) clean
	$(MAKE) PROD=1 efi
	@echo "Creating GPT release image..."
	@fat_bytes=$$(( $$(stat -f%z $(MODEL_BTW)) + $$(stat -f%z $(MODEL_BTV)) + 52428800 )); \
	fat_mb=$$(( (fat_bytes + 1048575) / 1048576 )); \
	fat_sectors=$$(( fat_mb * 2048 )); \
	total_sectors=$$(( fat_sectors + 2048 + 34 )); \
	dd if=/dev/zero of=bootai-release.img bs=512 count=$$total_sectors 2>/dev/null; \
	sgdisk --clear \
	       --new=1:2048:$$((2048 + fat_sectors - 1)) \
	       --typecode=1:EF00 \
	       --change-name=1:BOOTAI \
	       bootai-release.img; \
	esp_offset=$$(( 2048 * 512 )); \
	mformat -i bootai-release.img@@$$esp_offset -F -v BOOTAI ::; \
	mmd -i bootai-release.img@@$$esp_offset ::EFI ::EFI/BOOT ::rwkvos ::workspace ::drivers; \
	mcopy -i bootai-release.img@@$$esp_offset all_bootai.efi ::EFI/BOOT/BOOTX64.EFI; \
	mcopy -i bootai-release.img@@$$esp_offset wifi.conf.template ::wifi.conf; \
	mcopy -i bootai-release.img@@$$esp_offset $(MODEL_BTW) ::rwkvos/model.btw; \
	mcopy -i bootai-release.img@@$$esp_offset $(MODEL_BTV) ::rwkvos/vocab.btv; \
	echo "bootai-release.img ready ($$(ls -lh bootai-release.img | awk '{print $$5}'))"

# Run in QEMU (phase 4)
# Uses bootai.img (FAT32 disk image built with mtools)
run: bootai-p4.efi
	mcopy -o -i bootai.img bootai-p4.efi ::EFI/BOOT/BOOTX64.EFI
	mkdir -p esp
	cp $(OVMF_VARS) esp/ovmf-vars-session.fd
	qemu-system-x86_64 \
		-accel tcg,thread=multi,tb-size=2048 \
		-cpu max \
		-smp 2 \
		-drive if=pflash,format=raw,readonly=on,file=$(OVMF_CODE) \
		-drive if=pflash,format=raw,file=esp/ovmf-vars-session.fd \
		-drive file=bootai.img,format=raw,if=virtio \
		-m 8G \
		-display none \
		-serial stdio \
		-netdev user,id=net0,hostfwd=tcp::8080-:8080 \
		-device virtio-net-pci,netdev=net0 \
		-device virtio-rng-pci

# Run PROD build in QEMU (boots straight into chat, no menu)
run-prod:
	$(MAKE) clean
	$(MAKE) PROD=1 efi
	mcopy -o -i bootai.img all_bootai.efi ::EFI/BOOT/BOOTX64.EFI
	mkdir -p esp
	cp $(OVMF_VARS) esp/ovmf-vars-session.fd
	qemu-system-x86_64 \
		-accel tcg,thread=multi,tb-size=2048 \
		-cpu max \
		-smp 2 \
		-drive if=pflash,format=raw,readonly=on,file=$(OVMF_CODE) \
		-drive if=pflash,format=raw,file=esp/ovmf-vars-session.fd \
		-drive file=bootai.img,format=raw,if=virtio \
		-m 8G \
		-display none \
		-serial stdio \
		-netdev user,id=net0,hostfwd=tcp::8080-:8080 \
		-device virtio-net-pci,netdev=net0 \
		-device virtio-rng-pci

# Run phase 3 (no model, networking only)
run3: bootai.efi
	mkdir -p esp/EFI/BOOT esp/rwkvos esp/workspace
	cp bootai.efi esp/EFI/BOOT/BOOTX64.EFI
	echo "FS0:\EFI\BOOT\BOOTX64.EFI" > esp/startup.nsh
	cp $(OVMF_VARS) esp/ovmf-vars-session.fd
	qemu-system-x86_64 \
		-accel tcg,thread=multi,tb-size=2048 \
		-cpu max \
		-smp 2 \
		-drive if=pflash,format=raw,readonly=on,file=$(OVMF_CODE) \
		-drive if=pflash,format=raw,file=esp/ovmf-vars-session.fd \
		-drive file=bootai.img,format=raw,if=virtio \
		-m 8G \
		-display none \
		-serial stdio \
		-netdev user,id=net0,hostfwd=tcp::8080-:8080 \
		-device virtio-net-pci,netdev=net0 \
		-device virtio-rng-pci

# Create bootable USB/SD card — writes the same image QEMU uses
usb: bootai-p4.efi
ifndef DISK
	$(error Set DISK= to target device, e.g. make usb DISK=/dev/disk4)
endif
	mcopy -o -i bootai.img bootai-p4.efi ::EFI/BOOT/BOOTX64.EFI
	diskutil unmountDisk $(DISK)
	dd if=bootai.img of=$(DISK) bs=1m
	diskutil eject $(DISK)
	@echo "Ready. Boot from it on any x86_64 machine."

# Export model weights (run on host with Python + transformers)
# IMPORTANT: MODEL must match the .btw weights on disk (currently SmolLM2-135M)
MODEL ?= HuggingFaceTB/SmolLM2-135M-Instruct
export-model:
	python3 tools/export_weights.py \
		--model $(MODEL) \
		--quant q8 \
		--output esp/rwkvos/model.btw

export-vocab:
	python3 tools/export_weights.py \
		--model $(MODEL) \
		--vocab-only \
		--output esp/rwkvos/model.btw

test-iwn-crypto: iwn/iwn_crypto.c iwn/test_crypto.c
	cc -std=c11 -Wall -Wextra -O2 -o test_crypto iwn/test_crypto.c iwn/iwn_crypto.c && ./test_crypto && rm -f test_crypto

# rtl8111 host test: the driver against a simulated chip (test/host/rtl8111/)
RTL8111_TEST_SRC = test/host/rtl8111/test_rtl8111.c test/host/rtl8111/test_rtl8111_ring.c \
                   test/host/rtl8111/fake_chip.c \
                   rtl8111/rtl8111_hw.c rtl8111/rtl8111_ring.c rtl8111/rtl8111_cmd.c
test-rtl8111: $(RTL8111_TEST_SRC) rtl8111/rtl8111.h rtl8111/rtl8111_internal.h rtl8111/rtl8111_regs.h
	mkdir -p build/test
	cc -std=c11 -Wall -Wextra -Werror -O1 -fshort-wchar -I . -o build/test/test_rtl8111 $(RTL8111_TEST_SRC)
	./build/test/test_rtl8111

# drivers/nvk80 falcon microcode (FECS/GPCCS): our assembler builds it from drivers/nvk80/fuc/.
# Two steps, not a pipe: a failed preprocess must not hand fucasm an empty file.
FUCASM = build/nvk80/fucasm
FUCASM_SRC = drivers/nvk80/tools/fucasm.c drivers/nvk80/tools/fucasm_isa.c
NVK80_FUC = build/nvk80/fuc/hubgk110.fuc3.h build/nvk80/fuc/gpcgk110.fuc3.h build/nvk80/fuc/probe.fuc3.h
# nv_falcon.c includes the generated microcode
drivers/nvk80/nv_falcon.o: CFLAGS += -Ibuild/nvk80/fuc
drivers/nvk80/nv_falcon.o: $(NVK80_FUC)
$(FUCASM): $(FUCASM_SRC) drivers/nvk80/tools/fucasm.h
	mkdir -p build/nvk80
	cc -std=c11 -Wall -Wextra -Werror -O1 -o $@ $(FUCASM_SRC)
build/nvk80/fuc/%.s: drivers/nvk80/fuc/%.fuc3 $(wildcard drivers/nvk80/fuc/*.fuc drivers/nvk80/fuc/*.h)
	mkdir -p build/nvk80/fuc
	cc -E -P -CC -x c -o $@ $<
build/nvk80/fuc/%.fuc3.h: build/nvk80/fuc/%.s $(FUCASM)
	$(FUCASM) -o $@ $<
nvk80-fuc: $(NVK80_FUC)

# drivers/nvk80 kernels: our GK110 assembler (kepas) builds them from drivers/nvk80/kernels/*.kas
# into NVKB images (drivers/nvk80/nvkb.h) the driver compiles in. Nothing NVIDIA in the chain.
KEPAS = build/nvk80/kepas
KEPAS_SRC = drivers/nvk80/tools/kepas.c drivers/nvk80/tools/kepas_isa.c drivers/nvk80/tools/kepas_sched.c
$(KEPAS): $(KEPAS_SRC) drivers/nvk80/tools/kepas.h drivers/nvk80/nvkb.h
	mkdir -p build/nvk80
	cc -std=c11 -Wall -Wextra -Werror -O1 -o $@ $(KEPAS_SRC)
NVK80_KINC = $(wildcard drivers/nvk80/kernels/inc/*.kasi)
build/nvk80/kern/%.h: drivers/nvk80/kernels/%.kas $(NVK80_KINC) $(KEPAS)
	mkdir -p build/nvk80/kern
	$(KEPAS) -o $@ $<
build/nvk80/kern/%.h: drivers/nvk80/tests/kernels/%.kas $(KEPAS)
	mkdir -p build/nvk80/kern
	$(KEPAS) -o $@ $<
nvk80-kepas: $(KEPAS)
NVK80_KERN = $(addprefix build/nvk80/kern/, fixture.h matvec_q8.h fmath.h embed.h rmsnorm.h qknorm.h matvec_f32.h \
             rope.h attn.h silu_mul.h clock.h matvec_bf16.h embed_bf16.h)
NVK80_TEST_KERN = build/nvk80/kern/kitchen.h
# nv_kernel.c includes the kernels' NVKB images
drivers/nvk80/nv_kernel.o drivers/nvk80/nv_compute.o drivers/nvk80/nv_shim.o: CFLAGS += -Ibuild/nvk80/kern
drivers/nvk80/nv_kernel.o drivers/nvk80/nv_compute.o drivers/nvk80/nv_shim.o: $(NVK80_KERN)

# kepas vs envyas on the corpus (tests/ref), each form red-proven, the Phase 4 fixture from source
test-nvk80-kepas: $(KEPAS_SRC) drivers/nvk80/tools/kepas.h drivers/nvk80/nvkb.h drivers/nvk80/tests/test_kepas.c \
                  drivers/nvk80/tests/ref/kepas_corpus.kas drivers/nvk80/tests/ref/kepas_corpus.envyas \
                  drivers/nvk80/kernels/fixture.kas
	mkdir -p build/test
	cc -std=c11 -Wall -Wextra -Werror -O1 -DKEPAS_NO_MAIN -o build/test/test_nvk80_kepas drivers/nvk80/tests/test_kepas.c $(KEPAS_SRC)
	./build/test/test_nvk80_kepas

# drivers/nvk80 (K80 Phase 0 probe) against a fake board: bridges, two GK210 dies, PROM
NVK80_TEST_SRC = drivers/nvk80/tests/test_nv.c drivers/nvk80/tests/fake_nv.c drivers/nvk80/tests/fake_falcon.c drivers/nvk80/tests/fake_fifo.c drivers/nvk80/tests/fake_pgraph.c drivers/nvk80/tests/fake_sm.c drivers/nvk80/tests/fake_clk.c $(NVK80_SRC)
NVK80_FAL_TEST_SRC = drivers/nvk80/tests/test_falcon.c drivers/nvk80/tests/fake_nv.c drivers/nvk80/tests/fake_falcon.c drivers/nvk80/tests/fake_fifo.c drivers/nvk80/tests/fake_pgraph.c drivers/nvk80/tests/fake_sm.c drivers/nvk80/tests/fake_clk.c $(NVK80_SRC)
NVK80_FIFO_TEST_SRC = drivers/nvk80/tests/test_fifo.c drivers/nvk80/tests/fake_nv.c drivers/nvk80/tests/fake_falcon.c drivers/nvk80/tests/fake_fifo.c drivers/nvk80/tests/fake_pgraph.c drivers/nvk80/tests/fake_sm.c drivers/nvk80/tests/fake_clk.c $(NVK80_SRC)
NVK80_DEVINIT_TEST_SRC = drivers/nvk80/tests/test_devinit.c drivers/nvk80/tests/fake_nv.c drivers/nvk80/tests/fake_falcon.c drivers/nvk80/tests/fake_fifo.c drivers/nvk80/tests/fake_pgraph.c drivers/nvk80/tests/fake_sm.c drivers/nvk80/tests/fake_clk.c $(NVK80_SRC)
NVK80_KBIN_TEST_SRC = drivers/nvk80/tests/test_kbin.c drivers/nvk80/tests/fake_nv.c drivers/nvk80/tests/fake_falcon.c drivers/nvk80/tests/fake_fifo.c drivers/nvk80/tests/fake_pgraph.c drivers/nvk80/tests/fake_sm.c drivers/nvk80/tests/fake_clk.c $(NVK80_SRC)
NVK80_MV_TEST_SRC = drivers/nvk80/tests/test_matvec.c drivers/nvk80/tests/fake_nv.c drivers/nvk80/tests/fake_falcon.c drivers/nvk80/tests/fake_fifo.c drivers/nvk80/tests/fake_pgraph.c drivers/nvk80/tests/fake_sm.c drivers/nvk80/tests/fake_clk.c $(NVK80_SRC)
NVK80_FM_TEST_SRC = drivers/nvk80/tests/test_fmath.c drivers/nvk80/tests/fake_nv.c drivers/nvk80/tests/fake_falcon.c drivers/nvk80/tests/fake_fifo.c drivers/nvk80/tests/fake_pgraph.c drivers/nvk80/tests/fake_sm.c drivers/nvk80/tests/fake_clk.c $(NVK80_SRC)
NVK80_QW_TEST_SRC = drivers/nvk80/tests/test_qwen.c drivers/nvk80/tests/qwen_ref.c efi/gpu_qwen.c drivers/nvk80/tests/fake_nv.c drivers/nvk80/tests/fake_falcon.c drivers/nvk80/tests/fake_fifo.c drivers/nvk80/tests/fake_pgraph.c drivers/nvk80/tests/fake_sm.c drivers/nvk80/tests/fake_clk.c $(NVK80_SRC)
NVK80_RC_TEST_SRC = drivers/nvk80/tests/test_reclock.c drivers/nvk80/tests/fake_nv.c drivers/nvk80/tests/fake_falcon.c drivers/nvk80/tests/fake_fifo.c drivers/nvk80/tests/fake_pgraph.c drivers/nvk80/tests/fake_sm.c drivers/nvk80/tests/fake_clk.c $(NVK80_SRC)
NVK80_RAM_TEST_SRC = drivers/nvk80/tests/test_ram.c drivers/nvk80/tests/fake_nv.c drivers/nvk80/tests/fake_falcon.c drivers/nvk80/tests/fake_fifo.c drivers/nvk80/tests/fake_pgraph.c drivers/nvk80/tests/fake_sm.c drivers/nvk80/tests/fake_clk.c $(NVK80_SRC)
NVK80_GR_TEST_SRC = drivers/nvk80/tests/test_gr.c drivers/nvk80/tests/fake_nv.c drivers/nvk80/tests/fake_falcon.c drivers/nvk80/tests/fake_fifo.c drivers/nvk80/tests/fake_pgraph.c drivers/nvk80/tests/fake_sm.c drivers/nvk80/tests/fake_clk.c $(NVK80_SRC)
# the init-script interpreter alone (pure: no platform), and the host tool that runs it over a VBIOS file
NVK80_INIT_SRC = drivers/nvk80/nv_init.c drivers/nvk80/nv_vbios.c
# No GOT use and no absolute addresses in the driver objects, so it runs in a host that applies no
# relocations, where a GOT slot or a pointer stored in data holds a link-time address (BootAI
# applies them since efi/reloc.c; the driver stays independent of that). Hidden
# visibility (nv_internal.h) keeps every access RIP-relative; gcc can still turn a switch into a
# table of pointers (R_X86_64_64), which this catches too.
NVK80_BADREL = GOTPC|R_X86_64_(64|32|32S)
check-nvk80-got: $(NVK80_SRC:.c=.o)
	@n=$$(x86_64-elf-objdump -r $^ | grep -c -E '$(NVK80_BADREL)' || true); \
	if [ "$$n" != 0 ]; then echo "FAIL: $$n GOT or absolute relocations in drivers/nvk80"; \
	  x86_64-elf-objdump -r $^ | grep -E '$(NVK80_BADREL)' | head; exit 1; fi; \
	echo "check-nvk80-got: no GOT or absolute relocations"

test-nvk80: $(NVK80_TEST_SRC) $(wildcard drivers/nvk80/*.h) drivers/nvk80/tests/fake_nv.h $(NVK80_FUC) $(NVK80_KERN) \
            $(NVK80_TEST_KERN) drivers/nvk80/tests/fake_sm.h drivers/nvk80/tests/test_kbin.c drivers/nvk80/tests/test_matvec.c \
            drivers/nvk80/tests/test_devinit.c drivers/nvk80/tests/test_init.c \
            drivers/nvk80/tests/test_falcon.c drivers/nvk80/tests/fake_falcon.c drivers/nvk80/tests/fake_falcon.h \
            drivers/nvk80/tests/test_fifo.c drivers/nvk80/tests/fake_fifo.h \
            drivers/nvk80/tests/test_gr.c drivers/nvk80/tests/fake_pgraph.h drivers/nvk80/tests/fmath_ref.h \
            drivers/nvk80/tests/test_fmath_ref.c drivers/nvk80/tests/test_fmath.c drivers/nvk80/tests/test_qwen.c \
            drivers/nvk80/tests/qwen_ref.c drivers/nvk80/tests/qwen_ref.h efi/gpu_qwen.c efi/gpu_qwen.h \
            drivers/nvk80/tests/test_reclock.c drivers/nvk80/tests/fake_clk.c drivers/nvk80/tests/fake_clk.h \
            drivers/nvk80/tests/test_ram.c
	mkdir -p build/test
	cc -std=c11 -Wall -Wextra -Werror -O1 -ffp-contract=off -Ibuild/nvk80/fuc -Ibuild/nvk80/kern -o build/test/test_nvk80 $(NVK80_TEST_SRC) -lm
	./build/test/test_nvk80
	cc -std=c11 -Wall -Wextra -Werror -O1 -ffp-contract=off -Ibuild/nvk80/fuc -Ibuild/nvk80/kern -o build/test/test_nvk80_falcon $(NVK80_FAL_TEST_SRC) -lm
	./build/test/test_nvk80_falcon
	cc -std=c11 -Wall -Wextra -Werror -O1 -ffp-contract=off -Ibuild/nvk80/fuc -Ibuild/nvk80/kern -o build/test/test_nvk80_devinit $(NVK80_DEVINIT_TEST_SRC) -lm
	./build/test/test_nvk80_devinit
	cc -std=c11 -Wall -Wextra -Werror -O1 -ffp-contract=off -Ibuild/nvk80/fuc -Ibuild/nvk80/kern -o build/test/test_nvk80_fifo $(NVK80_FIFO_TEST_SRC) -lm
	./build/test/test_nvk80_fifo
	cc -std=c11 -Wall -Wextra -Werror -O1 -ffp-contract=off -Ibuild/nvk80/fuc -Ibuild/nvk80/kern -o build/test/test_nvk80_gr $(NVK80_GR_TEST_SRC) -lm
	./build/test/test_nvk80_gr
	cc -std=c11 -Wall -Wextra -Werror -O1 -ffp-contract=off -Ibuild/nvk80/fuc -Ibuild/nvk80/kern -o build/test/test_nvk80_kbin $(NVK80_KBIN_TEST_SRC) -lm
	./build/test/test_nvk80_kbin
	cc -std=c11 -Wall -Wextra -Werror -O1 -ffp-contract=off -Ibuild/nvk80/fuc -Ibuild/nvk80/kern -o build/test/test_nvk80_matvec $(NVK80_MV_TEST_SRC) -lm
	./build/test/test_nvk80_matvec
	cc -std=c11 -Wall -Wextra -Werror -O2 -ffp-contract=off -o build/test/test_nvk80_fmath_ref drivers/nvk80/tests/test_fmath_ref.c -lm
	./build/test/test_nvk80_fmath_ref
	cc -std=c11 -Wall -Wextra -Werror -O1 -ffp-contract=off -Ibuild/nvk80/fuc -Ibuild/nvk80/kern -o build/test/test_nvk80_fmath $(NVK80_FM_TEST_SRC) -lm
	./build/test/test_nvk80_fmath
	cc -std=c11 -Wall -Wextra -Werror -O1 -ffp-contract=off -Ibuild/nvk80/fuc -Ibuild/nvk80/kern -I. -o build/test/test_nvk80_qwen $(NVK80_QW_TEST_SRC) -lm
	./build/test/test_nvk80_qwen
	cc -std=c11 -Wall -Wextra -Werror -O1 -ffp-contract=off -Ibuild/nvk80/fuc -Ibuild/nvk80/kern -o build/test/test_nvk80_reclock $(NVK80_RC_TEST_SRC) -lm
	./build/test/test_nvk80_reclock
	cc -std=c11 -Wall -Wextra -Werror -O1 -ffp-contract=off -Ibuild/nvk80/fuc -Ibuild/nvk80/kern -o build/test/test_nvk80_ram $(NVK80_RAM_TEST_SRC) -lm
	./build/test/test_nvk80_ram
	cc -std=c11 -Wall -Wextra -Werror -O1 -o build/test/test_nvk80_init drivers/nvk80/tests/test_init.c $(NVK80_INIT_SRC)
	./build/test/test_nvk80_init

# every non-negative finite float's square root and 200 M divisions through the kernels' algorithm
# (drivers/nvk80/tests/fmath_ref.h) against the host's FPU: ~2 minutes
test-nvk80-fmath-full:
	mkdir -p build/test
	cc -std=c11 -Wall -Wextra -Werror -O2 -ffp-contract=off -o build/test/test_nvk80_fmath_ref drivers/nvk80/tests/test_fmath_ref.c -lm
	./build/test/test_nvk80_fmath_ref full

# nvinit VBIOS.rom: run a VBIOS's devinit scripts against a register file (nothing touches hardware)
build/nvk80/nvinit: drivers/nvk80/tools/nvinit.c $(NVK80_INIT_SRC) drivers/nvk80/nv_rom.c drivers/nvk80/nv_init.h
	mkdir -p build/nvk80
	cc -std=c11 -Wall -Wextra -Werror -O1 -o $@ drivers/nvk80/tools/nvinit.c $(NVK80_INIT_SRC) drivers/nvk80/nv_rom.c
nvk80-nvinit: build/nvk80/nvinit
# nvperf VBIOS.rom: the VBIOS's P-states, clock steps, voltages, VID lines (nothing touches hardware)
build/nvk80/nvperf: drivers/nvk80/tools/nvperf.c drivers/nvk80/nv_pstate.c drivers/nvk80/nv_pstate.h $(NVK80_INIT_SRC) drivers/nvk80/nv_rom.c drivers/nvk80/nv_init.h
	mkdir -p build/nvk80
	cc -std=c11 -Wall -Wextra -Werror -O1 -o $@ drivers/nvk80/tools/nvperf.c drivers/nvk80/nv_pstate.c $(NVK80_INIT_SRC) drivers/nvk80/nv_rom.c
nvk80-nvperf: build/nvk80/nvperf


# Byte-compare with nouveau's generated arrays (their first line is an SPDX tag). Then flip one
# opcode (xor -> or: same length, one hex digit of one word) and require exactly that to differ.
test-nvk80-fuc: $(NVK80_FUC) build/nvk80/fuc/hubgk110.s build/nvk80/fuc/gpcgk110.s
	@for f in hubgk110 gpcgk110; do \
	  tail -n +2 drivers/nvk80/tests/ref/$$f.fuc3.h | cmp - build/nvk80/fuc/$$f.fuc3.h || \
	  { echo "FAIL: $$f differs from nouveau's $$f.fuc3.h"; exit 1; }; done
	@awk '!d && sub(/xor \$$r8 8/, "or $$r8 8") { d = 1 } 1' build/nvk80/fuc/hubgk110.s > build/nvk80/fuc/flip.s
	@$(FUCASM) -o build/nvk80/fuc/flip.h build/nvk80/fuc/flip.s
	@n=$$(tail -n +2 drivers/nvk80/tests/ref/hubgk110.fuc3.h | cmp -l - build/nvk80/fuc/flip.h | wc -l | tr -d ' '); \
	if [ "$$n" != 1 ]; then echo "FAIL: one flipped opcode changed $$n characters (want 1)"; exit 1; fi
	@echo "test-nvk80-fuc: hub + gpc (gk110) byte-identical to nouveau's; a flipped opcode is caught"

# weights over HTTP, pure parts: SHA-256, URL, response head, manifest (test/host/netfetch/)
NETFETCH_TEST_SRC = test/host/netfetch/test_netfetch.c efi/ba_sha256.c efi/http_parse.c efi/manifest.c
test-netfetch: $(NETFETCH_TEST_SRC) efi/ba_sha256.h efi/http_fetch.h efi/model_fetch.h
	mkdir -p build/test
	cc -std=c11 -Wall -Wextra -Werror -O1 -I . -o build/test/test_netfetch $(NETFETCH_TEST_SRC)
	./build/test/test_netfetch

# .ingot load path: vendored Ingot decoder + bf16 .btw layout (test/host/ingot/, host libc)
INGOT_HOST_SRC = $(filter $(INGOT_DIR)/%,$(INGOT_SRC)) model/ingot_decode.c model/st_to_btw.c efi/ba_sha256.c
build/test/test_ingot: test/host/ingot/test_ingot.c $(INGOT_HOST_SRC) model/ingot_decode.h model/st_to_btw.h
	mkdir -p build/test
	cc -std=c11 -Wall -Wextra -Werror -O2 -D_DARWIN_C_SOURCE -D_DEFAULT_SOURCE -I . -I third_party/ingot \
	   -o $@ test/host/ingot/test_ingot.c $(INGOT_HOST_SRC) -lm -lpthread
test-ingot: build/test/test_ingot test/host/ingot/gen_tiny.c
	mkdir -p build/test/tiny
	cc -std=c11 -Wall -Wextra -Werror -O1 -o build/test/gen_tiny test/host/ingot/gen_tiny.c
	./build/test/gen_tiny build/test/tiny
	./build/test/test_ingot test/host/ingot/tiny.safetensors.ingot build/test/tiny

# ba_ingot_decode speed with BootAI's code flags (x86 Linux): see test/host/ingot/README.md
BENCH_CODE_FLAGS = -O3 -ftree-vectorize -msse4.2 -ffreestanding -fno-builtin -fno-stack-protector \
                   -std=c11 -D_DEFAULT_SOURCE -I . -I third_party/ingot
BENCH_INGOT_SRC = $(filter $(INGOT_DIR)/%,$(INGOT_SRC)) model/ingot_decode.c
build/bench/bench_decode: test/host/ingot/bench_decode.c $(BENCH_INGOT_SRC) efi/ba_mem.c
	rm -rf $@.obj && mkdir -p $@.obj
	for f in $(BENCH_INGOT_SRC); do cc $(BENCH_CODE_FLAGS) -c $$f -o $@.obj/$$(echo $$f | tr / _).o || exit 1; done
	cc $(BENCH_CODE_FLAGS) -c efi/ba_mem.c -o $@.obj/ba_mem.o
	cc -O2 -std=c11 -D_DEFAULT_SOURCE -I . -o $@ test/host/ingot/bench_decode.c $@.obj/*.o -lm -lpthread
.PHONY: bench-ingot
bench-ingot: build/bench/bench_decode

# ns_* over a firmware SNP (efi/ns_snp.c) against a fake SNP (test/host/ns_snp/)
test-ns-snp: efi/ns_snp.c test/host/ns_snp/test_ns_snp.c efi/ns_net.h efi/efi.h
	mkdir -p build/test
	cc -std=c11 -Wall -Wextra -Werror -O1 -fshort-wchar -I . -I efi -o build/test/test_ns_snp \
	   test/host/ns_snp/test_ns_snp.c efi/ns_snp.c
	./build/test/test_ns_snp


# ns_* TCP pool (efi/ns_tcp.c, efi/ns_tcp_api.c) against scripted peers (test/host/ns_tcp/)
NS_TCP_TEST_SRC = test/host/ns_tcp/test_ns_tcp.c efi/ns_tcp.c efi/ns_tcp_api.c
test-ns-tcp: $(NS_TCP_TEST_SRC) efi/ns_tcp_internal.h efi/ns_net.h efi/efi.h
	mkdir -p build/test
	cc -std=c11 -Wall -Wextra -Werror -O1 -fshort-wchar -I . -I efi -o build/test/test_ns_tcp $(NS_TCP_TEST_SRC)
	./build/test/test_ns_tcp

# ns_* DHCP client (efi/ns_dhcp.c): retransmission against a scripted server (test/host/ns_dhcp/)
test-ns-dhcp: efi/ns_dhcp.c test/host/ns_dhcp/test_ns_dhcp.c efi/ns_net.h efi/efi.h
	mkdir -p build/test
	cc -std=c11 -Wall -Wextra -Werror -O1 -fshort-wchar -I . -I efi -o build/test/test_ns_dhcp \
	   test/host/ns_dhcp/test_ns_dhcp.c efi/ns_dhcp.c
	./build/test/test_ns_dhcp

# parallel HTTP load for a board or QEMU's hostfwd (test/net/httpload.c)
build/test/httpload: test/net/httpload.c
	mkdir -p build/test
	cc -std=c11 -Wall -Wextra -Werror -O2 -o $@ $<

# QEMU: 8 parallel clients, 10k requests, 0 failures, 0 RSTs, server first byte p99 <= 5 ms
test-qemu-load: all_bootai.efi build/test/httpload
	test/qemu/rtl8139_boot.sh load
	NIC=e1000e test/qemu/rtl8139_boot.sh load
	LOAD="-c 6 -P 8 -i 2 -n 3000 -p /health" test/qemu/rtl8139_boot.sh load
# weights over HTTP end to end (needs MODEL_DIR with model.btw + vocab.btv, see the script)
test-qemu-netload: all_bootai.efi
	test/netboot/qemu_netload.sh ok
	test/netboot/qemu_netload.sh corrupt
	test/netboot/qemu_netload.sh missing
	NIC=rtl8139 test/netboot/qemu_netload.sh ok

# rtl8111 in headless QEMU (rtl8139 C+): takes the NIC, skips it when a firmware driver owns it,
# sends ARP, gets a DHCP lease and serves HTTP + the management API; e1000e boots unchanged;
# relocs: the relocations were applied at entry (memmap prints its type-name table)
test-qemu-rtl8139: all_bootai.efi
	test/qemu/rtl8139_boot.sh probe
	test/qemu/rtl8139_boot.sh owned
	test/qemu/rtl8139_boot.sh arp
	test/qemu/rtl8139_boot.sh reset
	test/qemu/rtl8139_boot.sh http
	test/qemu/rtl8139_boot.sh e1000e
	test/qemu/rtl8139_boot.sh relocs

# SSH crypto known-answer tests (ssh plan 1.4): SHA-256, X25519, Ed25519, chacha20-poly1305@openssh.com
SSH_CRYPTO_SRC = ssh/ba_chachapoly_ssh.c efi/ba_sha256.c efi/crypto/monocypher.c efi/crypto/monocypher-ed25519.c efi/crypto/ba_mlkem.c
test-ssh-crypto: test/host/ssh/test_ssh_crypto.c $(SSH_CRYPTO_SRC) ssh/ba_chachapoly_ssh.h
	mkdir -p build/test
	cc -std=c11 -Wall -Wextra -Werror -O1 -I . -o build/test/test_ssh_crypto test/host/ssh/test_ssh_crypto.c $(SSH_CRYPTO_SRC)
	./build/test/test_ssh_crypto

# SSH server core (ssh/): in-process client tests (integrity, auth, kex rules, window, fuzz) and
# the host server against stock OpenSSH (ssh plan 2.4 / 3.4). UBSan on; ASan where the host has it.
SSH_CORE_SRC = ssh/ba_ssh_transport.c ssh/ba_ssh_auth.c ssh/ba_ssh_channel.c ssh/ba_ssh_wire.c ssh/ba_ssh_keys.c $(SSH_CRYPTO_SRC)
SSH_CORE_HDR = ssh/ba_ssh.h ssh/ba_ssh_wire.h ssh/ba_ssh_keys.h ssh/ba_chachapoly_ssh.h
SSH_SAN ?= -fsanitize=undefined -fno-sanitize-recover=undefined
test-ssh-session: test/host/ssh/test_ssh_session.c test/host/ssh/ssh_test_client.c test/host/ssh/ssh_test_client.h $(SSH_CORE_SRC) $(SSH_CORE_HDR)
	mkdir -p build/test
	cc -std=c11 -Wall -Wextra -Werror -O1 -g $(SSH_SAN) -I . -o build/test/test_ssh_session test/host/ssh/test_ssh_session.c test/host/ssh/ssh_test_client.c $(SSH_CORE_SRC)
	./build/test/test_ssh_session

# direct-tcpip channels and held commands (ssh plan 4.7)
test-ssh-fwd: test/host/ssh/test_ssh_fwd.c test/host/ssh/ssh_test_client.c test/host/ssh/ssh_test_client.h $(SSH_CORE_SRC) $(SSH_CORE_HDR)
	@mkdir -p build/test
	cc -std=c11 -Wall -Wextra -Werror -O1 -g $(SSH_SAN) -I . -o build/test/test_ssh_fwd test/host/ssh/test_ssh_fwd.c test/host/ssh/ssh_test_client.c $(SSH_CORE_SRC)
	./build/test/test_ssh_fwd

build/test/ssh_host_server: test/host/ssh/ssh_host_server.c $(SSH_CORE_SRC) $(SSH_CORE_HDR)
	mkdir -p build/test
	cc -std=c11 -Wall -Wextra -Werror -O1 -g $(SSH_SAN) -I . -o $@ test/host/ssh/ssh_host_server.c $(SSH_CORE_SRC)

test-ssh-openssh: build/test/ssh_host_server
	test/host/ssh/openssh_interop.sh build/test/ssh_host_server

# ML-KEM-768 against the NIST ACVP vectors (FIPS 203): keygen, encaps, decaps, key checks
test-ssh-mlkem: test/host/ssh/test_ssh_mlkem.c test/host/ssh/vectors/mlkem768_acvp.txt efi/ba_sha256.c efi/crypto/ba_mlkem.c efi/crypto/ba_mlkem.h efi/crypto/ba_mlkem_config.h
	mkdir -p build/test
	cc -std=c11 -Wall -Wextra -Werror -O1 -g $(SSH_SAN) -I . -o build/test/test_ssh_mlkem test/host/ssh/test_ssh_mlkem.c efi/ba_sha256.c efi/crypto/ba_mlkem.c
	./build/test/test_ssh_mlkem

test-ssh-drbg: test/host/ssh/test_ssh_drbg.c ssh/ba_drbg.c ssh/ba_drbg.h $(SSH_CRYPTO_SRC)
	mkdir -p build/test
	cc -std=c11 -Wall -Wextra -Werror -O1 -g $(SSH_SAN) -I . -o build/test/test_ssh_drbg test/host/ssh/test_ssh_drbg.c ssh/ba_drbg.c $(SSH_CRYPTO_SRC)
	./build/test/test_ssh_drbg

test-ssh: test-ssh-crypto test-ssh-mlkem test-ssh-session test-ssh-fwd test-ssh-openssh test-ssh-drbg

clean:
	rm -f $(ALL_OBJ) $(ALL_OBJ:.o=.d) $(PHASE1_OBJ) $(PHASE3_OBJ) $(PHASE4_OBJ) \
	      bootai.elf bootai.so bootai.efi bootai-p4.efi bootai-release.img
	rm -rf esp/

# SSH inside BootAI in headless QEMU (ssh plan 4.3), stock OpenSSH from the host
test-qemu-gpu: all_bootai.efi
	test/qemu/gpu_boot.sh

# push + hot reload in headless QEMU (ssh plan 5.5): cycles, refusals, install, a returning and a hanging image
build/test/pe_entry_patch: test/host/reload/pe_entry_patch.c
	@mkdir -p build/test
	cc -std=c11 -Wall -Wextra -Werror -O1 -o $@ $<
test-qemu-reload: all_bootai.efi build/test/pe_entry_patch
	test/qemu/reload_boot.sh

test-qemu-ssh: all_bootai.efi
	test/qemu/ssh_boot.sh repl
	test/qemu/ssh_boot.sh serve
	test/qemu/ssh_boot.sh tunnel
	test/qemu/ssh_boot.sh rng
	test/qemu/ssh_boot.sh jitter
	test/qemu/ssh_boot.sh off
	test/qemu/ssh_boot.sh nokeys
