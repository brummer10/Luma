# LUmaHost

`LUmaHost` is the core hosting library used by **Luma**.  
It provides a small, modular LV2 hosting implementation with pluggable engines and UI backends.

The design focuses on **clarity, separation of concerns, and minimal LV2 hosting logic**.

---

# Overview

Multiple plugin instances are managed by `MultiHost`.

```
MultiHost
 └── multiple LV2/Clap/VST3-Host instances
```

Shared infrastructure:

- shared UI thread
- shared worker thread

---

### MultiHost

Manages multiple plugin instances and shared infrastructure.

Responsibilities:

- instance lifetime
- shared UI thread

---
