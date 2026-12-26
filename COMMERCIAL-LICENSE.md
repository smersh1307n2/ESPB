# ESPB — Commercial License

**ESPB** (the embedded bytecode runtime, JIT/AOT compilers, Module Manager, CoAP remote-control protocol, LLVM IR translator, and desktop client) is **dual-licensed**:

1. **Open Source — GNU Affero General Public License v3.0 (GNU AGPLv3)** — see [`LICENSE`](LICENSE).
2. **Commercial License** — governed by the terms summarized below and executed per customer/product agreement.

---

## Why Dual Licensing?

Under **GNU AGPLv3**, if you embed ESPB (`components/espb`, `components/espb_manager`, `components/espb_ctl_coap`, or ESPB `components/libffi` glue) in firmware, distribute applications/libraries built with it, or deploy modified ESPB translator/management services over a network, you must release the corresponding source code of your entire combined firmware/application/service under **GNU AGPLv3** (including Section 13 network-service source-disclosure obligations).

A **Commercial License** removes AGPLv3 copyleft and source-disclosure obligations so you can:

* Ship **closed-source / proprietary ESP32 & ESP32-C3 firmware** with dynamic `.espb` module loading, Interpreter, JIT, and persistent Flash AOT XIP execution.
* Distribute **commercial IoT hardware products** and proprietary field-updatable plugins/contracts (`espb_mgr_ctl`, `espb_ctl_coap`, `Espb.ControlClient`) under your own EULA.
* Embed or deploy the **LLVM-IR → `.espb` translator** (`projects/llvm_espb`) and desktop tooling (`projects/ESPB_Desktop_Client`) inside private CI/CD pipelines, internal tools, or commercial SaaS products without open-sourcing your proprietary software.

---

## License-Only Model (No Support Included)

ESPB is independently maintained. To keep commercial licensing simple and affordable:

* **License-Only by default**: A Commercial License grants usage, compilation, and proprietary distribution rights **AS IS**, with **no support obligations, maintenance guarantees, or SLA** included.
* **Optional engineering/support**: Dedicated integration help, custom opcode/platform work, or SLA support is strictly separate and only provided if explicitly contracted in writing.

---

## Commercial Tiers

| Tier | Intended Scope |
| --- | --- |
| **Indie / Single Product** | One commercial hardware/firmware product line or single internal/closed-source application without AGPLv3 source disclosure. |
| **Business / Multi-Product** | Multiple products, OEM hardware lines, or internal teams within one company, including `Espb.ControlClient` / `ESPB_Desktop_Client` branding. |
| **OEM / Enterprise / SaaS** | Organization-wide platform license, hosted `.bc → .espb` translation services (`projects/llvm_espb`), and custom commercial terms. |

*(Every commercial license covers the ESPB runtime/manager/CoAP/translator components authored for ESPB; see Third-Party Components below.)*

---

## Third-Party Components & Attributions

A Commercial License applies strictly to original ESPB code authored by Smersh. Third-party open-source dependencies retain their respective licenses:

* **`libffi` core (`components/libffi/LICENSE-libffi.txt`)**: **MIT License** (*Copyright (c) 1996-2025 Anthony Green, Red Hat, Inc and others*). ESPB-specific FreeRTOS/Xtensa/RISC-V runtime integration and IRAM closure pool (`components/libffi/LICENSE`) are dual-licensed as part of ESPB.
* **ESP-IDF** components: governed by Espressif's Apache-2.0 / third-party notices.
* **Toolchain dependencies (`projects/llvm_espb` / `projects/ESPB_Desktop_Client`)**: `LLVMSharp`, `libLLVM`, `ClangSharp.Interop`, and `.NET` packages remain under their respective upstream licenses (Apache-2.0 with LLVM Exception / MIT).

---

## Contact & Licensing Inquiries

* **Email**: `smersh@bk.ru` (please include your company/name, target product or service, and desired tier)
* **Project / Boosty**: https://boosty.to/espb
* **Web Translator**: http://espb.runasp.net/

Copyright (c) 2025-2026 Smersh. All rights reserved for commercial licensing.
