# New Pokémon Snap Recomp — Linux Port

<p align="center">
  <img src="docs/logo/snap-recomp-logo.svg" alt="Snap Recomp" width="560">
</p>

<p align="center">
  <b>Unofficial, independently maintained Linux port of <a href="https://github.com/finalpantasy/new-pokemon-snap-recomp">New Pokémon Snap Recomp</a>.</b><br>
  Native static recompilation for Linux x86_64. Bring your own legally dumped copy of New Pokémon Snap version 2.0.1.
</p>

<p align="center">
  <img alt="Platform: Linux x86_64 only" src="https://img.shields.io/badge/platform-Linux%20x86__64-0078D6">
  <img alt="Graphics: Vulkan" src="https://img.shields.io/badge/graphics-Vulkan-AC162C">
  <img alt="Game version: 2.0.1" src="https://img.shields.io/badge/game%20version-2.0.1-informational">
  <a href="https://github.com/didslima/new-poke-snap-switch-recomp-linux/releases/latest"><img alt="Latest release" src="https://img.shields.io/github/v/release/didslima/new-poke-snap-switch-recomp-linux"></a>
</p>

> [!IMPORTANT]
> This repository contains the Linux port's code only. It does not include the game, game code, ROMFS, encryption keys, or other copyrighted game assets. You must provide your own legally dumped copy of the game and the required update files.

## Download

**Latest stable release: [v1.5.0-linux.2](https://github.com/didslima/new-poke-snap-switch-recomp-linux/releases/tag/v1.5.0-linux.2)**

[Download the Linux x86_64 AppImage](https://github.com/didslima/new-poke-snap-switch-recomp-linux/releases/download/v1.5.0-linux.2/New-Pokemon-Snap-Linux-v1.5.0-linux.2-x86_64.AppImage)

SHA-256:

```text
90654e445cf751add06878df6eddc0c04ee38085c290bee234f01142856864c1
```

Verify the downloaded file and make it executable:

```bash
echo '90654e445cf751add06878df6eddc0c04ee38085c290bee234f01142856864c1  New-Pokemon-Snap-Linux-v1.5.0-linux.2-x86_64.AppImage' | sha256sum -c -
chmod +x New-Pokemon-Snap-Linux-v1.5.0-linux.2-x86_64.AppImage
```

The release also publishes `SHA256SUMS` and its Ed25519 signature (`SHA256SUMS.sig`). See the [release page](https://github.com/didslima/new-poke-snap-switch-recomp-linux/releases/tag/v1.5.0-linux.2) for the verification assets and release details.

## What’s new in v1.5.0-linux.2

- Redesigned Linux launcher and first-run setup wizard.
- Import your own game from either an extracted game folder or an NSP/XCI dump, together with the version 2.0.1 update NSP and your own `prod.keys`.
- Validation of source files, including CNMT/NCA and RomFS integrity checks.
- Native NSO-to-ELF conversion as part of setup; players no longer need to prepare the internal ELF and library artifacts manually.
- Persistent, content-addressed preparation cache with resumable work.
- Cache data is kept separate from saves, profiles, and settings.
- Linux AppImage packaging includes a self-contained ShaderHarness.
- Linux-only release and CI scope.

See the [v1.5.0-linux.2 release notes](https://github.com/didslima/new-poke-snap-switch-recomp-linux/releases/tag/v1.5.0-linux.2) for the complete changes.

## First launch

1. Download the AppImage from the [latest release](https://github.com/didslima/new-poke-snap-switch-recomp-linux/releases/latest).
2. Make it executable and launch it.
3. Follow the setup wizard.
4. Select either:
   - **Extracted game folder**, or
   - **NSP/XCI dump**, together with the **2.0.1 update NSP** and your own **`prod.keys`**.
5. Review the validation results and estimated disk usage.
6. Start preparation. The launcher displays progress; preparation can be resumed if interrupted.
7. When setup is complete, choose **Play**.

The original game files remain yours and are not included in the AppImage. Do not share your game dump or keys.

## System requirements

- Linux x86_64.
- A system with **glibc 2.35 or newer**.
- A Vulkan-capable GPU and a working Vulkan driver.
- Sufficient free disk space for your game files and the generated preparation cache.

The published AppImage is built against an Ubuntu 22.04 baseline. Older glibc environments are not supported.

## Updating

Download the newer AppImage from the [releases page](https://github.com/didslima/new-poke-snap-switch-recomp-linux/releases) and replace your existing application file when you choose to upgrade. Keep the previous AppImage until the new version has been tested.

Release downloads include SHA-256 checksums and Ed25519 signature files. Verify release authenticity using the published verification assets and instructions before running an update.

**Auto-update status:** the application exposes update-status information, including its installed version and signing-key state. This should not be confused with a confirmed end-to-end automatic update flow: this README does not claim that the launcher automatically downloads and installs a newer AppImage.

Your game dump, saves, profiles, settings, and preparation cache are not part of the AppImage. Do not delete those data directories when replacing the application.

## Project scope

This repository is an independently maintained **Linux-only** port. Windows compatibility, Windows builds, and Windows CI are outside the scope of this project; the upstream project remains responsible for its own platform support.

The port is based on [finalpantasy/new-pokemon-snap-recomp](https://github.com/finalpantasy/new-pokemon-snap-recomp), created and maintained by [finalpantasy](https://github.com/finalpantasy).

## Building and contributing

Build instructions, Linux packaging details, architecture notes, and contributor guidance are maintained in the repository's `docs/` and `scripts/` directories. Start with [docs/linux-port.md](docs/linux-port.md).

Please do not submit game dumps, extracted game assets, `prod.keys`, private signing keys, or other copyrighted or secret material.

## License and credits

This unofficial Linux port is based on [finalpantasy/new-pokemon-snap-recomp](https://github.com/finalpantasy/new-pokemon-snap-recomp).

See [LICENSE](LICENSE) and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for licensing terms and third-party notices. New Pokémon Snap is a trademark of Nintendo and The Pokémon Company. This project is unaffiliated with them.
