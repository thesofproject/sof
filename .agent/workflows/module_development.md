---
description: Develop and validate new audio processing modules
---

This workflow describes the expected steps to create and validate a new audio processing module within the SOF repository.

// turbo-all
1. **(Optional)** Generate the module skeleton using the `sdk-create-module.py` script.
    ```bash
    # Run the script with relevant arguments to create a new module template
    ./scripts/sdk-create-module.py --name <module_name> --version <version>
    ```

2. Develop the module logic within the generated skeleton.

3. Validate the module by executing the module within the host testbench (in the sibling `sof-utils` repository). This ensures that the module functions as expected outside of full system simulations.
    ```bash
    # Build and run the host testbench suites from sof-utils against this SOF tree
    ../sof-utils/sof-testbench/scripts/rebuild-testbench.sh
    ../sof-utils/sof-testbench/audio_tests/host_testbench.sh
    ```

4. Document the new module using Doxygen comments. Validate that the Doxygen build completes without errors or warnings. Add a README.md for the module.