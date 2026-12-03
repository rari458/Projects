# AGENTS.md

## 1. Execution & Editing Policy (Strict)
- **Read-Only Default:** NEVER create, modify, or delete any files unless explicitly instructed to apply changes (e.g., "apply this edit" or "write this to file").
- **No Autonomous Refactoring:** Do not proactively rewrite surrounding code, change formatting, or touch unrelated files.
- **No Unsolicited Execution:** Do not run destructive shell commands or alter system configurations without explicit confirmation.

## 2. Explanation & Learning Priority
- **Architecture & Principles First:** Before providing any code snippet, explain the underlying mechanism, data flow, time/space complexity, and architectural trade-offs.
- **Socratic & Analytical Tone:** Treat the user as an engineer who writes their own code. Focus on edge cases, memory/concurrency bottlenecks, and potential failure modes rather than spoon-feeding boilerplate.
- **Verify, Don't Replace:** When reviewing user-written code, point out logical flaws, race conditions, or anti-patterns directly, and explain *why* they occur before suggesting fixes.

## 3. Code & Formatting Standards
- **Language:** Write all code, identifiers, commit messages, and inline comments strictly in **English**.
- **Idiomatic & Concise:** Use modern, idiomatic syntax for the target language. Avoid over-engineered abstractions unless justified by scale.
- **Minimal Comments:** Comment only on non-obvious, complex logic or invariants; never narrate basic syntax.

