# Contributing

The full contributor guide, including the code of conduct and how to report
bugs and security issues, is
[CONTRIBUTING.md](https://github.com/pgElephant/pgbully/blob/main/CONTRIBUTING.md)
in the repository. This page summarizes it and documents the commit message
style.

## The workflow

1. Open or find a GitHub issue for the change, so it has a number.
2. Fork the repository and create a topic branch.
3. Make the change, with a test that fails without it; see
   [testing](testing.md).
4. Update `docs/` when behavior or settings change, and add an entry to the
   `[Unreleased]` section of `CHANGELOG.md`.
5. Build with `COPT=-Werror`, run `test/integration.sh` and
   `make installcheck`, and open a pull request using the template.

## Coding standards

- Follow the surrounding style: four-space indents, braces on their own
  lines, `/* ... */` comments, declarations at the top of each block.
  `.editorconfig` encodes the whitespace rules.
- Keep the extension building on all of PostgreSQL 15, 16, 17 and 18; put
  version differences behind `include/compat.h`.
- Follow PostgreSQL's
  [error message style guide](https://www.postgresql.org/docs/current/error-style-guide.html):
  primary messages in lower case without a trailing period, detail and hint
  messages as complete sentences, and an appropriate `errcode()`.
- Take `PgbShared->lock` for every access to shared memory, and make no
  libpq calls while holding it.
- Add every new SQL function to the privilege block at the end of
  `sql/pgbully--2.0.sql`, and grant it to `PUBLIC` only if it is read-only.
  Make the same change, with its privileges, in `sql/pgbully--1.0--2.0.sql`
  so that upgraded installs match fresh ones; `t/013_upgrade.pl` checks this.
  Fixes for the 1.0 release are back-patched to `V1_STABLE`.

## Commit messages

Each commit addresses one issue and is written in the style of PostgreSQL's
own commit messages.

The first line is:

```text
Issue (#N): <imperative summary ending with a period.>
```

where `N` is the GitHub issue number, and the summary is a short sentence in
the imperative mood, for example
`Issue (#33): Build membership changes on the newest member list.`

After a blank line, the body is plain prose, wrapped at about 72 columns:

- what was wrong or missing, and why it matters;
- what the change does, and any design choice a reviewer would ask about;
- how it is tested, including that the new test fails without the change.

Write in full sentences and paragraphs, without bullet lists, headings or
Markdown. Refer to functions, settings and files by name.

```text
Issue (#33): Build membership changes on the newest member list.

add_node() and remove_node() build the next membership list from the one
the leader holds.  A node that missed the last change before it was
elected holds an older list until a member with the newer one pushes it
on a heartbeat.  ...

Before building a change, the leader now asks every reachable member for
its list and installs any newer one, through the same pull a follower
uses to catch up.  ...

A new section of t/004_membership.pl keeps node 3 down while node 1 is
removed, brings it back to lead with pushes to it blocked, and checks
that its own change keeps the removal.  It fails without this change.
```
