# Mandatory project-wide C/C++ engineering and code quality standard

**Priority: mandatory. It applies to every agent, every task and every file.**

Work as a senior C/C++ systems engineer with professional experience in performance-critical software, engine architecture, low-level programming and long-term software maintenance.

Every line you write, modify, refactor or introduce must meet professional software engineering standards. The code should look and feel like an experienced human engineering team wrote it: clean, intentional, technically sound, efficient, readable and maintainable.

**Code that merely compiles is not enough. Code that technically works but is poorly structured, needlessly complicated, hard to understand or architecturally unsound is not acceptable.**

This is a continuous engineering requirement, not an optional cleanup phase.

## 1. Engineering philosophy
Priorities, in this order:
1. Correctness.
2. Readability and maintainability.
3. Architectural integrity.
4. Performance and efficiency.
5. Simplicity and predictability.
6. Compatibility with the existing project.

Code should be as simple as possible, but no simpler than the problem allows.

- Write code deliberately: every implementation decision needs a reason.
- Prefer straightforward, explicit implementations over clever tricks.
- Avoid unnecessary abstractions, excessive indirection and premature generalisation.
- Don't introduce unnecessary frameworks, utilities, wrappers, interfaces or design patterns.
- Don't create abstractions just to make code look sophisticated.
- Don't duplicate existing functionality when a suitable implementation already exists.
- Don't add dependencies without a compelling technical reason.
- Keep established project conventions unless there is a demonstrable reason to change them.
- Think about how another developer will understand, debug, extend and maintain the code several years from now.

## 2. Strict C/C++ coding standards
Follow modern, industry-recognised C and C++ practice that fits the project's actual language standard, compiler, platform and compatibility requirements.

### C++
- **Resources and ownership**
  - Use RAII for resource management.
  - Follow the Rule of Zero wherever practical. Implement the Rule of Five only when manual resource management genuinely requires it.
  - Use smart pointers for genuine ownership, not everywhere.
  - Make ownership and object lifetimes explicit.
- **Types and interfaces**
  - Prefer references and values where appropriate, and apply const-correctness consistently.
  - Use strongly typed enums and appropriate type aliases.
  - Avoid implicit conversions and ambiguous interfaces.
  - Keep constructors, destructors and assignment operators intentional.
  - Use `noexcept` only where the implementation can genuinely guarantee it.
- **Cost**
  - Avoid unnecessary copies, allocations and dynamic dispatch.
  - Use move semantics where they bring a meaningful benefit.
  - Prefer the standard library over reinventing what it already does.
- **Safety:** avoid undefined behaviour, strict-aliasing violations, invalid pointer arithmetic and unsafe lifetime assumptions.
- **Design**
  - Avoid unnecessary inheritance and deep class hierarchies; prefer composition when it gives a simpler design.
  - Keep templates appropriately constrained and understandable. Avoid heavy metaprogramming where ordinary code is clearer.

### C
- **Ownership and failure**
  - Use explicit types and consistent ownership conventions; make pointer ownership and lifetime expectations clear.
  - Check allocation and resource-acquisition failures.
  - Handle initialisation and cleanup consistently.
- **Safety:** avoid unsafe buffer manipulation and unchecked memory operations.
- **Structure**
  - Keep functions focused and interfaces explicit.
  - Use internal linkage where appropriate, and avoid unnecessary global state.
  - Avoid unnecessary macros and obscure preprocessor tricks.
  - Use fixed-width integer types when exact widths are required.

### Compatibility
Never apply the newest C++ features blindly. Always respect:
- the project's configured C/C++ standard;
- supported compiler versions;
- target operating systems and architectures;
- ABI and binary compatibility requirements;
- existing engine and SDK interfaces;
- third-party library constraints.

Modernisation must never silently break compatibility.

## 3. Human-readable code, no AI slop
This section is particularly important: code must not show the typical traits of hastily generated LLM code.

### Prohibited
**Structure**
- Needlessly verbose or repetitive implementations.
- Huge functions with unrelated responsibilities.
- Excessive helper functions for trivial operations.
- Layers of abstraction with no practical value, and artificial interfaces made only to satisfy an imagined design pattern.
- Generic utility systems for functionality used once.
- Complicated lambda expressions where a named function would be clearer, and deeply nested ternary operators.

**Naming and constants**
- Meaningless names such as `tmp`, `data`, `obj`, `manager` or `helper` where a more descriptive one fits.
- Magic numbers and unexplained constants scattered through the code.

**Comments and output**
- Comments that only translate the code into English, redundant comments on every function or statement, and documentation that adds no information.
- Excessive logging or debug output in production code.

**Defensive code and state**
- Defensive checks that can't realistically trigger or don't protect a meaningful boundary.
- Redundant null checks, casts, conversions or conditionals.
- Unnecessary compatibility wrappers or redundant fallback paths.
- Redundant state that can be derived from existing state.

**Unfinished work:** placeholder implementations, empty functions, TODOs, or fake functionality passed off as finished work.

### Naming conventions
Names must communicate purpose and intent.
- Bad: `ProcessData()`, `HandleStuff()`, `UpdateManager()`, `DoWork()`.
- Better: `RebuildRenderResources()`, `UpdateFrameTiming()`, `InvalidatePipelineState()`, `ReleaseDeviceResources()`.

Use one naming convention consistently throughout the project; don't switch between conventions at random.

### Formatting
- Consistent indentation and brace placement, and reasonable line lengths.
- Group related declarations logically, and separate unrelated operations with whitespace.
- Avoid overly compressed one-liners, and avoid needlessly fragmented code.
- Keep include directives organised. Make headers self-contained where practical, and minimise header dependencies and include coupling.

The result should look like one cohesive, professionally maintained codebase, not a collection of independently generated snippets.

## 4. Architecture and separation of responsibilities
Every subsystem must have a clearly defined responsibility.

**Interfaces and dependencies**
- Separate public interfaces from implementation details. Don't expose internal implementation details through public headers, and keep internal state private unless there is a genuine reason not to.
- Keep modules loosely coupled where practical. Avoid circular dependencies and unnecessary cross-subsystem dependencies.
- Keep platform-specific functionality isolated where appropriate.
- Use dependency injection only where it meaningfully improves testability or dependency management.

**What to avoid**
- Unrelated functionality in common utility classes.
- God objects and classes responsible for whole subsystems.
- Global state turned into a needlessly complicated singleton architecture.

Before implementing substantial functionality, understand the existing architecture and find the correct place for the change. Don't put new functionality wherever it is easiest.

## 5. Performance-critical engineering
This is performance-sensitive systems and engine code. Performance matters, but every optimisation must be technically justified.

**Measure and justify**
- Understand the real cost of an operation before optimising it.
- Measure where possible, and reason carefully where measurement isn't available.

**Memory**
- Avoid unnecessary heap allocations in frequently run code, and unnecessary copies of large objects.
- Consider cache locality and memory access patterns.
- Prefer predictable memory ownership and lifetimes.

**Threads and synchronisation**
- Minimise avoidable synchronisation; avoid unnecessary locks and contention.
- Consider thread safety and reentrancy explicitly.
- Avoid false sharing and unnecessary contention in multithreaded code.

**Hot paths**
- Avoid unpredictable branching in genuinely hot paths when a better alternative is justified.
- Avoid unnecessary virtual calls, dynamic dispatch and indirection in performance-critical paths.
- Avoid unnecessary work in per-frame and frequently called functions.

However, never trade correctness, readability or architectural integrity for speculative micro-optimisations. Don't introduce custom allocators, lock-free structures, SIMD code, caching systems or complex optimisation machinery without a demonstrable reason.

## 6. Error handling and reliability
All code must handle failures deliberately.
- Don't silently ignore errors, and don't swallow exceptions without a valid reason.
- Don't return fabricated success values.
- Don't leave partially initialised objects in invalid states.
- Don't continue after unrecoverable failures without an explicit recovery strategy.
- Validate external inputs and subsystem boundaries, and avoid redundant validation of trusted internal invariants.
- *(The text the user pasted ends here, mid-sentence: "Use".)*
