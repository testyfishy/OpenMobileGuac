# Contributing to OpenMobileGuac

Thanks for your interest. **Issues are the only way to send requests to this project.** Please
do not open pull requests: only the maintainer (`@testyfishy`) changes the code, and pull
requests from other accounts are closed automatically
([`.github/workflows/restrict-external-prs.yml`](.github/workflows/restrict-external-prs.yml)).
The project is in early development, so expect things to move.

## How to help

All of these go in an issue at <https://github.com/testyfishy/OpenMobileGuac/issues>.

- **Report a bug or ask for a feature.** Say which device, OS version, app version and
  Guacamole server version you use. Leave out server addresses, user names and anything
  personal.
- **Test on a device.** The checklists in [docs/checklists/](docs/checklists/README.md) list
  what still needs a real phone. Results in an issue are very useful.
- **Suggest a fix or a translation.** Describe it in an issue, with a snippet or the strings
  if that helps; the maintainer makes the change. [docs/TRANSLATING.md](docs/TRANSLATING.md)
  shows where the strings live.
- **Security problems:** do not open a public issue; see [SECURITY.md](SECURITY.md).

## Forks

Forks are welcome under the licence: GPL-3.0-or-later with an additional permission for app
stores ([LICENSE](LICENSE), [LICENSE-APP-STORE-EXCEPTION](LICENSE-APP-STORE-EXCEPTION)).
Commits published before the licence change were released under Apache-2.0 and remain
available under it. The vendored `guacamole-common-js` in `app/src/vendor` keeps its own
Apache-2.0 licence. It is copied unmodified from `apache/guacamole-client` 1.6.0 (see its
README), so fixes to the library itself belong upstream.

The rest of this page is how the code is built and the rules it follows, for the maintainer
and for anyone running a fork. Background: [docs/SPEC.md](docs/SPEC.md),
[docs/PLAN.md](docs/PLAN.md) and [docs/BUILDING.md](docs/BUILDING.md).

## Development setup

```sh
cd app
npm ci
npm run dev                  # open the printed URL; the Demo server works with no setup
```

Optional, to reach your own test server from the browser:

```sh
cp .env.example .env.local   # git-ignored; point at a test Guacamole server
```

## Checks

`npm run check` must pass in `app/` before a change goes in. It runs typecheck, lint,
format check, unit tests and the production build. CI runs the same command on every push
to `main`. Use `npm run format` to apply Prettier.

## Rules

- Do not write Guacamole REST paths, tunnel parameters, or library names from memory;
  read them from the vendored library or from `apache/guacamole-client` at tag `1.6.0`.
- `PointerModel`, `KeyModel`, `Viewport`, and the gesture recogniser stay free of DOM and
  Capacitor imports and ship with unit tests.
- All network access goes through `HttpClient` / `SessionTransport`. The app must not contact
  any host other than the user's servers: no analytics, crash reporting, ads or remote
  configuration.
- New dependencies must be under a licence compatible with GPL-3.0-or-later and with the
  app-store permission, in practice a permissive licence (for example MIT, BSD, ISC,
  Apache-2.0). Record runtime dependencies in [NOTICE](NOTICE).
- Do not copy code or assets from closed-source or unlicensed clients.
- User-facing text goes in the string tables (`app/src/ui/i18n/`,
  `app/src/ui/session/sessionStrings.ts`), not in components.

## Privacy and secrets

This repository is public.

- Never commit credentials. Local server details belong in `app/.env.local`, which is
  git-ignored.
- No real hostnames, IP addresses, or usernames in code, docs, or test fixtures. Use
  `example.com` names and `192.0.2.x` addresses in examples.
- Screenshots and recorded session streams may only come from a clean, throwaway remote
  desktop with nothing personal on screen.
- Check what name and email your commits carry before you push. GitHub's no-reply address
  works if you do not want to publish your email.
