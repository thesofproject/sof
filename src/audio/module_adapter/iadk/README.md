# Intel Audio Development Kit (`module_adapter/iadk`)

The `iadk` directory provides the Module Adapter implementation for external 3rd-party audio algorithms developed using the **Intel Audio Development Kit (IADK)**.

Unlike the native SOF `module_interface` API (written primarily in C), the IADK modules are object-oriented C++ classes that derive from `intel_adsp::ProcessingModuleInterface`. The SOF `IadkModuleAdapter` acts as a C++ to C "glue layer" that wraps these IADK methods so they can be natively plugged into the SOF `module_adapter` pipeline without modification to the module's pre-compiled binary.

## Architecture and Class Hierarchy

The system defines an `IadkModuleAdapter` class which internally holds an instance of the 3rd-party `ProcessingModuleInterface`.

```mermaid
classDiagram
    class SOF_ModuleAdapter {
        +init
        +process
        +bind
    }

    class iadk_wrapper {
        iadk_wrapper_process
        iadk_wrapper_init
    }

    class IadkModuleAdapter {
        -processing_module_
        +IadkModuleAdapter_Init
        +IadkModuleAdapter_Process
        +IadkModuleAdapter_SetConfiguration
    }

    class ProcessingModuleInterface {
        +Init
        +Process
        +SetConfiguration
        +Reset
    }

    class IADK_3rdParty_Algorithm {
        +Init
        +Process
    }

    SOF_ModuleAdapter --> iadk_wrapper : C Function Pointers
    iadk_wrapper --> IadkModuleAdapter : Instantiates and Wraps
    IadkModuleAdapter --> ProcessingModuleInterface : Polymorphic Interface
    ProcessingModuleInterface <|-- IADK_3rdParty_Algorithm : Inherits
```

## System Agent and Instantiation Flow

Because the actual module resides in an external binary, it requires a "System Agent" to correctly instantiate the C++ objects during the component's `init` phase.

The adapter accepts IADK API 4.5.0 and 4.5.2 binaries. API 4.5.2
extends the detector interface with `WritePattern()`, adds
`SystemAgentInterface3::GetBssBase()`, and appends a versioned lookup
entry to the system service table. The existing table and vtable slots
keep their API 4.5.0 layout.

The system agent packs the module ID (high 16 bits) and instance ID (low 16 bits)
into a resource ID for module creation. The adapter caches the same ID at
construction for subsequent callbacks. Each call temporarily stores the ID in
Zephyr's thread custom data slot and restores the previous value on return. This keeps
nested calls and callbacks in different threads independent. Only the IADK
notification wrapper fills the originating ID in module-event payloads. Native
notification creation does not use this context.

1. The OS host driver sends an IPC `INIT_INSTANCE` command for the module.
2. The `system_agent_start()` function intercepts this, invokes the dynamic module's `create_instance` entry point (which invokes a `ModuleFactory`).
3. If the entry point provides a null module placeholder, the `SystemAgent`
   resolves it to the instance BSS allocated by the library manager after
   verifying that the module object fits in that region.
4. The `SystemAgent` deduces the pin count (interfaces) and initial pipeline configurations using `ModuleInitialSettingsConcrete`.
5. The factory allocates the concrete algorithm and checks it back into SOF through `SystemAgent::CheckIn`.

```mermaid
sequenceDiagram
    participant IPC
    participant SA
    participant Fac
    participant Mod

    IPC->>SA: Trigger Mod Creation
    SA->>Fac: CI invokes create_instance
    SA->>SA: Resolve instance BSS placeholder
    Fac->>Fac: Deduce BaseModuleCfgExt
    Fac->>Mod: operator new instantiate

    Fac->>SA: SystemAgent CheckIn Module
    SA->>Adp: Create new IadkModuleAdapter Module

    SA-->>IPC: Return CPP adapter to C Pipeline
```

## Data Buffer Translation

A significant task of `IadkModuleAdapter_Process` is converting SOF's underlying buffer formats to IADK's `InputStreamBuffer` and `OutputStreamBuffer` structures.

Instead of letting the module directly touch the SOF `comp_buffer` (which could change with SOF version updates), the adapter uses the abstraction APIs (`source_get_data` / `sink_get_buffer`) and wraps them:

1. Limit each input to one source `min_available` portion (one IBS), then
   request its continuous memory pointer from `source_get_data()`.
2. Construct an `intel_adsp::InputStreamBuffer` pointing to that continuous memory chunk.
3. Call the IADK `processing_module_.Process()`.
4. Release precisely the amount of consumed data using `source_release_data()`.

Input-only detector endpoints are processed even when no audio sink is
connected. Their output descriptors remain empty, so the module can consume
and inspect each IBS without producing downstream audio.
