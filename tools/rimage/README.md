# rimage

`rimage` is a DSP firmware image creation and signing tool targeting the DSP on certain Intel System-on-Chip (SoC). This is used by the [Sound Open Firmware (SOF)](https://github.com/thesofproject/sof) to generate binary image files.

## Building

`rimage` is normally built automatically by `scripts/xtensa-build-zephyr.py` using the `tomlc99` project fetched by `west update` into `<workspace>/modules/rimage/tomlc99`.

If needed, `rimage` can be built manually with CMake:

```shell
$ cmake -B build/ -S tools/rimage/
$ cmake --build build/
```

Pass `-DTOMLC99_DIR=/path/to/tomlc99` if building outside a west workspace. The `build/rimage` executable can then be copied to a directory in the PATH. Zephyr users can run `west config rimage.path /path/to/rimage/build/rimage`; Zephyr documentation and `west sign -h` have more details.

## Testing tomlc99 changes with SOF Continuous Integration

`tomlc99` is pinned in `west.yml` (`modules/rimage/tomlc99`). To test unmerged `tomlc99` commits against SOF CI, push the commits to a GitHub fork of `thesofproject/tomlc99`, temporarily point `tomlc99` in `west.yml` to your fork/revision in a draft SOF PR, and iterate until CI is green before submitting the `tomlc99` PR and final `west.yml` bump.

## Deep Dive: ELF to Image Conversion and Manifest Structure

`rimage` is responsible for converting standard ELF libraries and executables into DSP-compatible firmware images. It parses input ELF files, extracts loadable sections, calculates cryptographic hashes and signatures, and encapsulates them with platform-specific manifests.

### The Build Process (ELF to Image)

```mermaid
graph TD
    A[Command Line Args] --> B[Initialize ADSP Config]
    C[Input ELF Files] --> D[Parse ELF Headers & Sections]
    D --> E[Register Modules & Metadata]
    B --> F[Allocate Manifest Memory]
    E --> F
    F --> G["Copy .text, .rodata to Image Buffer"]
    G --> H["Hash Module Segments (SHA-256 / SHA-384)"]
    H --> I["Finalize Manifest Headers (CSS/CSE/FW Desc)"]
    I --> J[Sign Root Manifest with RSA Key]
    J --> K[Write Output Files]
    K --> L[.ri Signed Image]
    K --> M[.uns Unsigned Module]
    K --> N[.met Manifest Metadata]
```

1. **Configuration Initialization**: `rimage` parses its command-line arguments to find the ADSP machine configuration (e.g., Apollolake `apl`, Tigerlake `tgl`, Meteorlake `mtl`). This configuration defines the specific sizes, offsets, and versions the firmware image will require.
2. **Parsing ELF Files**: The `module_open()` and `module_parse_sections()` functions read the ELF headers (`.text`, `.rodata`, `.bss`). These sections are extracted to form the payload of the modules.
3. **Module Registration**: `rimage` reads either the `.module` metadata section directly from the embedded ELF, or a corresponding `TOML` configuration file, which holds instructions on module attributes (e.g., UUID, thread affinity, entry points).
4. **Manifest and Memory Allocation**: Space is pre-allocated for the firmware image. `man_init_image_xxx()` loads the ADSP template manifest into the start of the image buffer. Then, `man_copy_elf_sections()` copies `.text` and `.rodata` sections directly into the buffer, aligning properties sequentially up to `MAN_PAGE_SIZE` (4096 bytes).
5. **Cryptographic Hashing**: Using `hash_sha256()` or `hash_sha384()` (depending on the platform), `rimage` generates a cryptographic digest of each module's `.text` and `.rodata` block. These hash digests are stored in the respective `sof_man_module` entries of the manifest.
6. **Manifest Signing**: Once all modules and internal structures are mapped, the entire structure is finalized with converged security headers (`ri_css_xxx_hdr_create`, `ri_cse_create`). The root manifest signature is then signed (`ri_manifest_sign_...()`) with an RSA private key.
7. **Writing the Payload**: Finally, the newly encapsulated firmware is written to a `.ri` file (`man_write_fw_mod()`). `rimage` also outputs a stripped `.uns` (unsigned module payload) and `.met` (manifest metadata) file for debugging.

### Manifest Structure

```mermaid
graph TD
    A[FW Image Manifest]
    A --> B[1. CSS Header]
    A --> C[2. CSE Header]
    A --> D[3. Firmware Descriptor]
    A --> E[4. Module Entries Array]
    A --> F[5. ADSP Extension Metadata]

    B --> B1("RSA Signatures")
    B --> B2("Public Key & Modulus")

    C --> C1("Security Partitions Directory")

    D --> D1("Versions & Build IDs")
    D --> D2("num_module_entries")

    E --> E1[Module 0]
    E --> E2[Module N]
    E1 --> E1a("UUID, Entry Point")
    E1 --> E1b("Segment Relative Offsets")
    E1 --> E1c("SHA Hash of Sub-Segments")

    F --> F1("Proprietary Components")
    F --> F2("Hardware Specific Hashes")
```

The firmware image begins with a structured Manifest. Different platforms use altered sizes and variants (e.g., v1.5, v1.8, v2.5, ace_v1.5), but they typically follow the same overarching hierarchy (note: ordering of CSS and CSE headers may be swapped depending on the manifest version - e.g., v1.8+/v2.5 places CSE first):

1. **CSS Header** (CSS header struct, e.g. `struct css_header_v1_8`, `struct css_header_v2_5`): Cryptographic Signature Structure. Defines the fundamental size, modulus, public key, and RSA signatures used to authenticate the firmware image on the CSME/DSP side.
2. **CSE Header** (CSE partition directory header struct, e.g. `struct CsePartitionDirHeader`, `struct CsePartitionDirHeader_v2_5`): Converged Security Engine Header. A directory mapping security partitions to the ADSP firmware metadata.
3. **Firmware Descriptor** (`struct sof_man_fw_desc` and versioned variants):
   - `header`: Holds the basic firmware versions, build IDs, `preload_page_count`, and the `num_module_entries`.
4. **Module Entries** (`struct sof_man_module`): An array corresponding to each module contained in the image.
   - `struct_id`: Has the literal value `"$AME"`.
   - `name`, `uuid`, `entry_point`, `affinity`.
   - `segment`: Details on the relative position `file_offset` and memory offset `v_base_addr` of `.text`, `.rodata`, and `.bss` partitions.
   - `hash`: SHA-256 or SHA-384 digest of the active segment.
5. **ADSP Extension Metadata** (e.g., `sof_man_adsp_meta_file_ext_v2_5`): Additional proprietary component descriptors attached after the base manifest, frequently hashed recursively for verification integrity.
