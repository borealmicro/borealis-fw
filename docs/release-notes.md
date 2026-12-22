# Release notes

Each firmware release on GitHub has notes in its description. The Borealis app shows them as the changelog: when it offers an update, and when you tap a version in a controller's settings. Write them for both readers: people deciding whether to update, and developers reading on GitHub.

## Format

Markdown, in up to four sections, in this order. Leave out any that would be empty.

```markdown
## What's new

- New features, in plain language: what you can do now and where to find it.

## Fixes

- Problems fixed, described as the user saw them ("Scenes only played on some panels of large layouts").

## For developers

- API, protocol and build changes, with paths and links.

## Installing

Update from the Borealis app, or over USB. `borealis-fw-aurora-<version>.bin` is for Borealis for Nanoleaf Aurora (BRL-A1), and `borealis-fw-shapes-<version>.bin` is for Borealis for Nanoleaf Shapes.
```

The app shows **What's new** and **Fixes**, and any other section, but hides **For developers** and **Installing**. It matches those two headings by name, ignoring case.

## What the app renders

- `##` and `###` headings (a `#` heading counts as `##`)
- paragraphs, and bullet lists (`-`, `*` or `1.`), with continuation lines indented
- `**bold**`
- `` `code` ``, shown as plain text
- links, shown as their text only (the app doesn't open them)

Images, tables, HTML and nested lists aren't rendered, so keep them in **For developers**.

## Style

- Every model shares the same notes. When something is only for one, say which ("Borealis for Nanoleaf Shapes: …").
- Plain and concise, with Canadian spelling (colour, labelled), as on the website.
- In the sections the app shows, no API paths, ports or file names. Say what changed for the person using the lights.
- Use only facts the firmware confirms. Don't promise dates or features.
