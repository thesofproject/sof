---
description: Develop and validate new audio processing modules
---

This workflow describes the expected steps to create and validate a new audio processing module within the SOF repository.

// turbo-all
1. Create and develop the new module logic under `src/audio/<module_name>/` (using `src/audio/template/` as a reference, registering a UUID in `uuid-registry.txt`, and adding any required Kconfig/CMake/TOML entries).

2. Validate the module by executing the module within the host testbench. This ensures that the module functions as expected outside of full system simulations.
    ```bash
    # Configure and run the testbench against the developed module
    ./scripts/host-testbench.sh -l <path_to_module_library>
    ```

3. Document the new module using Doxygen comments. Validate that the Doxygen build completes without errors or warnings. Add a README.md for the module.