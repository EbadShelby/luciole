<p align="center">
  <img src="assets/icons/dev.noctalia.luciole.svg" alt="Luciole Logo" width="192" />
</p>

<p align="center">
  <a href="https://github.com/noctalia-dev/luciole/commits">
    <img src="https://img.shields.io/github/last-commit/noctalia-dev/luciole?style=for-the-badge&labelColor=FFF59B&color=FFF59B&logo=git&logoColor=070722&label=commit" alt="Last commit" />
  </a>
  <a href="https://github.com/noctalia-dev/luciole/releases/latest">
    <img src="https://img.shields.io/github/v/release/noctalia-dev/luciole?style=for-the-badge&labelColor=FFF59B&color=FFF59B&logo=github&logoColor=070722&label=release" alt="Latest release" />
  </a>
  <a href="https://github.com/noctalia-dev/luciole/stargazers">
    <img src="https://img.shields.io/github/stars/noctalia-dev/luciole?style=for-the-badge&labelColor=FFF59B&color=FFF59B&logo=github&logoColor=070722" alt="GitHub stars" />
  </a>
  <a href="https://docs.noctalia.dev/luciole/">
    <img src="https://img.shields.io/badge/docs-FFF59B?style=for-the-badge&logo=gitbook&logoColor=070722&labelColor=FFF59B" alt="Documentation" />
  </a>
  <a href="https://discord.noctalia.dev">
    <img src="https://img.shields.io/badge/discord-FFF59B?style=for-the-badge&labelColor=FFF59B&logo=discord&logoColor=070722" alt="Discord" />
  </a>
</p>

# Luciole

A native Wayland file manager built to stay smooth: quick to start, fluid when scrolling through large folders, and previews that never block the window.

It offers grid, list and Miller column views, tabs, split view and rich file previews, and runs on any Wayland compositor. It also serves as the Open and Save file picker for other applications through xdg-desktop-portal. It pairs naturally with [Noctalia](https://github.com/noctalia-dev/noctalia) and [Umbriel](https://github.com/noctalia-dev/umbriel). Under the hood: C++23, direct Wayland and OpenGL ES, with no Qt or GTK.

<table>
  <tr>
    <td><a href="assets/screenshots/quick-look.png"><img src="assets/screenshots/quick-look.png" alt="Quick Look dialog previewing a wallpaper over the grid view" width="440" /></a></td>
    <td><a href="assets/screenshots/list-grouped.png"><img src="assets/screenshots/list-grouped.png" alt="Downloads in list view, grouped by type, with the preview pane" width="440" /></a></td>
  </tr>
  <tr>
    <td><a href="assets/screenshots/columns-text-preview.png"><img src="assets/screenshots/columns-text-preview.png" alt="Column view with a Markdown file previewed as text" width="440" /></a></td>
    <td><a href="assets/screenshots/split-view.png"><img src="assets/screenshots/split-view.png" alt="Split view with a wallpaper grid and the Downloads list" width="440" /></a></td>
  </tr>
</table>

## Why Luciole?

We wanted a file manager that responds as fast as we can move. Folders with thousands of files should open and scroll without a stutter, thumbnails should fill in as you go instead of freezing the view, and a second window should not cost a second application.

That shaped how Luciole is built:

- **GPU rendering:** the interface draws directly through OpenGL ES, so scrolling, zooming and resizing stay fluid even with many thumbnails on screen.
- **Nothing blocks the window:** folder listing, file operations and thumbnail decoding run in the background, and image decoding happens in sandboxed helper processes.
- **One process, many windows:** every window shares a single process, so extra windows and tabs stay light on memory.
- **Shared caches:** thumbnails are reused from the standard freedesktop cache, so folders you have already browsed in other file managers appear instantly.

It also aims to be complete enough for everyday work with archives, network shares and large photo folders, while staying consistent with the rest of the Noctalia family.

To understand the values and philosophy guiding the project, read our [ethos](https://noctalia.dev/ethos).

## Features

- **Browsing:** grid, list and optional Miller columns, with tabs, separate windows, split view, adjustable zoom, sortable detail columns and Type/Date Modified grouping in Grid and List
- **Navigation and search:** clickable breadcrumbs, path completion, recursive filename search and instant filtering of the current folder
- **Thumbnails and previews:** images, video, text and PDF pages, plus file and media metadata
- **File operations:** copy, move, links, batch rename, folder merging, conflict choices, Trash and restoration, with [Undo and Redo](docs/user/undo-redo.md) for most actions
- **Archives:** browse, create and extract, with password prompts for [encrypted formats](docs/user/archives.md#supported-inputs)
- **Places:** an adaptive sidebar with shared bookmarks, mounted drives, LUKS unlock prompts and optional folder trees
- **File picker:** a [portal backend](docs/user/file-picker.md) that provides Luciole's Open and Save dialogs to other applications
- **Desktop integration:** SFTP, SMB and WebDAV locations, Open With, terminal actions and [custom scripts](docs/user/scripts.md)
- **Configuration:** built-in settings, live-reloaded TOML, icon themes and configurable colors

## Install and run

See the [installation guide](docs/user/installation.md) for Arch Linux, Fedora, Debian and Ubuntu packages, source builds and Nix. Signed release artifacts are on the [releases page](https://github.com/noctalia-dev/luciole/releases); [MAINTAINERS.md](MAINTAINERS.md) lists the trusted signers and the signature policy. Then launch Luciole from your application menu, or from a terminal:

```sh
luciole
luciole ~/Downloads
```

## Configuration

Open Settings with Ctrl+, or from the main menu; changes apply immediately. For manual configuration, use `~/.config/luciole/config.toml`. The [configuration guide](docs/user/configuration.md) covers every preference.

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md) for development builds, code style and checks, and the [design notes](docs/design/README.md) for architecture. Bug reports are always welcome on the [issue tracker](https://github.com/noctalia-dev/luciole/issues); help and discussion happen on [Discord](https://discord.noctalia.dev).

Translations are welcome on [Noctalia Translate](https://i18n.noctalia.dev).

## Donations

Donations are appreciated but completely optional.

<p>
  <a href="https://www.buymeacoffee.com/noctalia">
    <img src="https://img.shields.io/badge/Buy_Me_a_Coffee-FFF59B?style=for-the-badge&logo=buymeacoffee&logoColor=070722&labelColor=FFF59B" alt="Buy Me a Coffee">
  </a>
  <a href="https://ko-fi.com/noctaliadev">
    <img src="https://img.shields.io/badge/Ko--fi-FFF59B?style=for-the-badge&logo=kofi&logoColor=070722&labelColor=FFF59B" alt="Ko-fi">
  </a>
</p>

## License

MIT License. See [LICENSE](LICENSE) for details.

## Star History

<p align="center">
  <a href="https://noctalia.dev/luciole">
    <img src="https://api.noctalia.dev/stars-animated/luciole" alt="Star History" />
  </a>
</p>
