# FBX host session

Open FBX files directly in `usdview` with Lotus and
[usd-fbx-plugins v0.8.1](https://github.com/animu-sphere/usd-fbx-plugins/releases/tag/v0.8.1).
This Formation uses OpenUSD 26.08 `lookdev` on Windows x86_64, Python 3.13,
OpenStrata 0.23.21 and a Vulkan 1.3 device with ray queries.

## Prepare the artifacts

From the repository root in PowerShell 7, pull the pinned runtime and plugin.

```powershell
ost artifact pull oci://ghcr.io/animu-sphere/openstrata-runtime-cy2026-lookdev@sha256:b840ed4690aa39d4582bc03c0a09fa7bab717216635b55a4eb718482dbfb196b --expect-artifact sha256:b982656c07dd9147973e3c7197d9b050ee48dd1ac291988f7e6025c76c4a785b --require-kind runtime
ost runtime pull cy2026 --profile lookdev --from-artifact sha256:b982656c07dd9147973e3c7197d9b050ee48dd1ac291988f7e6025c76c4a785b
ost artifact pull oci://ghcr.io/animu-sphere/usd-fbx-plugins@sha256:9de91c4cf29103e627140c18d7127e08be856374023e2d40a755097c3693f74c --expect-artifact sha256:082f01b50d42a5fc24ce9fe353f4b4b7fd4f900dae336e381e47f842d1351555 --require-kind plugin --require-sbom --require-provenance
```

With the [build prerequisites](../../docs/guides/BUILDING.md) installed,
build and import the Lotus Hydra package for the same runtime.

```powershell
ost build --profile lookdev --intent hydra --jobs auto
ost package --profile lookdev --intent hydra
$version = (Get-Content -Raw VERSION).Trim()
ost artifact import "dist/lotus/$version/cy2026-windows-x86_64-py313-lookdev--hydra"
```

## Lock and run

Use the full artifact digest printed by the import. Run the session from
its own directory so `testusdview` can find the fixture and script.

```powershell
Set-Location formations/fbx-host-session
$lotusDigest = Read-Host 'Lotus artifact digest including sha256 prefix'
(Get-Content -Raw formation.toml.in).Replace('@LOTUS_ARTIFACT@', $lotusDigest) |
    Set-Content -Encoding utf8NoBOM formation.toml
ost formation lock formation.toml
ost formation doctor formation.toml
ost formation run formation.toml
```

The smoke test uses the triangle from
[Merlin's FBX session](https://github.com/animu-sphere/hydra-merlin/tree/main/formations/fbx-host-session).
It checks the FBX file format, default prim, mesh topology and active Lotus
renderer, then waits for convergence and saves `fbx-triangle.png`.
The generated manifest, lock, image and run evidence stay local.

To open your own model from the same directory, override the command.

```powershell
ost formation run formation.toml -- usdview "C:/path/to/model.fbx" --renderer Lotus
```
