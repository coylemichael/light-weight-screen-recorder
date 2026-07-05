---
name: lwsr-drift-workflow
description: "Use when: drift workflow, handoff, next context window, context handoff, resume later, research codebase, write research, create plan, plan from research, continue from handoff. Routes to ./references/handoff.md, ./references/plan.md, or ./references/research-codebase.md."
argument-hint: "handoff | plan | research"
---

# LWSR Drift Workflow

Use this skill for the repository's `drift/<feature>/...` workflow artifacts.

## Route The Request

- If the user asks for a **handoff**, **next context window**, **context handoff**, **save state**, **continue later**, **wrap up**, or **snapshot current state**, read and follow [handoff.md](./references/handoff.md).
- If the user points at a research document and asks to **plan**, **make actionable**, **set up implementation**, or **prepare next session**, read and follow [plan.md](./references/plan.md).
- If the user asks to **research**, **document how code works**, **explain architecture/data flow**, or **write codebase research**, read and follow [research-codebase.md](./references/research-codebase.md).

## Required Behavior

1. Load the selected skill reference document before doing the workflow.
2. Follow that document's constraints exactly, especially path rules and output format.
3. Resolve the feature identifier from `drift/<feature>/...` paths when possible.
4. Write artifacts under the repository root only, using the destination required by the process document.
5. For handoffs, document current state factually: what is done, what changed, what remains, and next steps.
6. For continuing from an existing handoff, trust the handoff and pick up from its `Next Steps` section.

## Do Not

- Do not write drift artifacts into memory systems, temp folders, VS Code storage, or user-profile folders.
- Do not invent a feature identifier if no path or context identifies one; ask the user.
- Do not re-research when the selected process document says to trust the existing research or handoff.
