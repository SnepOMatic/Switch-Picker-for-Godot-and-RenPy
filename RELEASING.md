# Releasing

Three repositories publish what the picker installs, each with GitHub Actions:

| Repository | Files | Tag | Workflow |
| --- | --- | --- | --- |
| [godot](https://github.com/SnepOMatic/Godot-for-Nintendo-Switch) | `godot4_loader.nro`, `godot3_loader.nro`, `dotnet.zip` | `*-switch` | `switch_release.yml` |
| [RenPy-Switch](https://github.com/SnepOMatic/RenPy-Switch) | `renpy_loader.nro` | `*-switch` | `switch_release.yml` |
| [Switch-Picker-for-Godot-and-RenPy](https://github.com/SnepOMatic/Switch-Picker-for-Godot-and-RenPy) (this one) | `game_picker.nro` | `v*` | `release.yml` |

To publish: push the branch, then push a new tag.

    git tag 4.7.3.2-switch
    git push origin 4.7.3.2-switch

Any new tag name with that ending will do (`v*` for this one; `switch-v*` works for the others too). It isn't
what the picker compares. The build number in the version (`4.7.3-b101`)
is 100 + the number of runs of the workflow, so it only goes up. Don't rename the workflow files: that would
start the count again, and pickers would take the new builds for older ones.

- godot builds the heads of both branches (`GODOT4_BRANCH` and `GODOT3_BRANCH` in the workflow), whichever one
  the tag is on. An engine whose branch hasn't changed since the last release is taken over from it unchanged.
- `dotnet.zip` (the .NET class library for C# games) is taken over from the last release too, until `DOTNET_ID` in
  the workflow changes.
- Each release has a `version.json`, which is what the picker reads. It looks at the release marked "Latest", so
  other releases (such as RenPy-Switch's `ci-deps-1`) have to be pre-releases.
- RenPy-Switch needs `ci-deps-1` once: see its `ci/make_ci_deps.sh`. It builds SDL3 from SnepOMatic/SDL3-Switch,
  branch `switch-sdl-3.5.x`.
- "Run workflow" on the Actions page is a trial run: it builds, but publishes nothing. GitHub only shows that
  button if the workflow is also in the repository's default branch.
- If a build fails, fix it, push, and tag again with a new name. A failed run publishes nothing.
- Renaming a repository means changing its name in `updater.h`. GitHub redirects the old address, so pickers that
  are already installed keep working, until something else takes the old name.
