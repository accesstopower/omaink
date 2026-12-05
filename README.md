# OmaInk

Draw over your whole screen while you teach, present or record, using a mouse,
a pen tablet, or an iPad's Apple Pencil. The ink floats above every app, so any
screen recorder, OBS, Zoom or Meet picks it up. When you aren't drawing, clicks
go straight through to the apps underneath.

![OmaInk notes drawn over a coding lesson on the Omarchy desktop](docs/screenshot.png)

- **Pen** with pressure, a **calligraphy nib** whose strokes are thin along
  the nib and full width across it, a **marker**, a **highlighter**, and a
  **laser pointer** that fades away.
- **Arrows, boxes and circles**, an **eraser**, undo and redo, and a clear
  that undo brings back.
- **White or dark board**, for when you want a blank page instead of the screen.
- **Steady strokes**, which smooth out hand shake and tablet jitter as you
  write, so lines come out cleaner. Nothing moves once it's written.
- **iPad or any tablet as the drawing pad.** Open the address OmaInk shows (or
  scan its QR code) in Safari. Your computer's screen appears on the tablet,
  and what you draw there shows up live on the computer. You don't need to
  install anything on the tablet.

## Install

```sh
bin/install
```

This builds the package and installs it with `makepkg`. OmaInk then shows up in
the app launcher (`Super + Space`). It needs `layer-shell-qt`, `grim` and
`openssl`, which the package pulls in, plus `qrencode` if you want the pairing
QR code.

After installing a new version, quit the one that's running (`omaink quit`)
and start OmaInk again. Commands talk to the running copy, so an older one
left running answers them the old way.

To toggle drawing with a key, add a line to `~/.config/hypr/bindings.lua`:

```lua
o.bind("SUPER + ALT + D", "Draw on screen", "omaink toggle")
```

On an older Omarchy that still has `~/.config/hypr/bindings.conf`, add this
instead:

```ini
bindd = SUPER ALT, D, Draw on screen, exec, omaink toggle
```

## Use

Press your key (or pick OmaInk in the launcher) to start drawing on the screen
you're working on. A thin frame and the toolbar show that clicks are going to
the ink. Press `Esc` to get your desktop back. The ink stays on screen until
you clear it.

| Key | Does |
| --- | --- |
| `P` `C` `M` `H` | Pen, calligraphy nib, marker, highlighter |
| `L` | Laser pointer |
| `A` `R` `O` | Arrow, box, circle |
| `E` | Eraser (right-click also erases, with any tool) |
| `1`–`8` | Colors |
| `[` `]` | Thinner, thicker |
| `N` | Nib angle (15°, 30°, 45°, 0°) |
| `W` | White board, dark board, none |
| `B` | Steady strokes on or off |
| `Ctrl+Z` / `Ctrl+Shift+Z` | Undo / redo |
| `Delete` | Clear |
| `T` | Move the toolbar to the other edge |
| `Esc` or `Space` | Stop drawing |
| `?` | Show every shortcut and the tablet's address |
| `Q` | Quit (asks first if there's ink) |

### Drawing from an iPad

1. Put the iPad on the same Wi-Fi as the computer.
2. Run `omaink pad` in a terminal and scan the QR code it prints with the
   iPad's camera, or open the address in Safari. While drawing, `?` shows
   the same QR code on screen.
3. Tap **Share → Add to Home Screen** to give the pad its own icon.

The address includes a private pairing key, so other people on the network
can't see your screen or draw on it. `omaink pad reset` makes a new key if
you've shared the old one.

By default the pad uses plain HTTP on your local network, which needs no
setup. Anyone who can watch your network traffic could see the key and the
screen mirror, so on a network you don't trust, turn on HTTPS.

#### Optional: HTTPS

HTTPS keeps the key and the screen mirror private on any network. There are
three ways to turn it on. Whichever you use, OmaInk notices within a minute,
including renewed certificates, so there's no need to restart it.

**OmaInk's own certificate (no account or domain needed).** Run:

```sh
omaink pad trust
```

OmaInk makes a certificate authority that lives only on this computer, and
prints a QR code. Scan it on the iPad once and follow the page that opens:
install the profile, then turn it on under **Settings → General → About →
Certificate Trust Settings**. Before installing, check that the profile's
SHA-256 fingerprint matches the one printed in the terminal, since the page
itself arrives over plain HTTP. Then scan `omaink pad` as usual. When the
computer's address changes, OmaInk issues itself a new certificate and the
iPad keeps working.

The authority can only vouch for home, office and Tailscale addresses
(10.x, 172.16–31.x, 192.168.x and 100.64–127.x), never for a website, so
even someone who copied it off your computer couldn't use it to impersonate
one. `omaink pad trust off` removes it; also remove the profile on the iPad
under **Settings → General → VPN & Device Management**.

**A certificate of your own.** Put these files in `~/.config/omaink/pad-tls/`
(under `$XDG_CONFIG_HOME` if set). They take priority over OmaInk's own.

| File | Contents |
| --- | --- |
| `host` | The DNS name or IP address the tablet uses to reach the computer, matching a name on the certificate. Several may go on separate lines, best first. |
| `cert.pem` | PEM certificate chain, with the server certificate first, followed by any intermediates. |
| `key.pem` | Matching unencrypted RSA or EC private key in PEM format. Keep this file readable only by your account. |

Two common sources:

- **Tailscale:** if the computer and the tablet are on the same tailnet with
  HTTPS certificates turned on, `tailscale cert <machine>.<tailnet>.ts.net`
  writes a certificate and key the iPad already trusts. Put that name in
  `host`. The certificate lasts 90 days, so run it again before then.
  Tablets then connect through Tailscale, which a firewall rule for your
  home network doesn't cover. With ufw, let them in with:

  ```sh
  sudo ufw allow in on tailscale0 to any port 7777 proto tcp comment omaink
  ```
- **Let's Encrypt, with a domain you own:** point a name such as
  `ink.example.com` at the computer's local address (an `A` record to
  `192.168.1.20`, say), then get a certificate with a DNS challenge, which
  works even though the computer isn't reachable from the internet. With
  [lego](https://go-acme.github.io/lego/) (`sudo pacman -S lego`) and a
  Cloudflare API token, for example:

  ```sh
  export CLOUDFLARE_DNS_API_TOKEN=...
  lego --path ~/.local/share/lego --email you@example.com --dns cloudflare -d ink.example.com run
  mkdir -p ~/.config/omaink/pad-tls && cd ~/.config/omaink/pad-tls
  ln -sf ~/.local/share/lego/certificates/ink.example.com.crt cert.pem
  ln -sf ~/.local/share/lego/certificates/ink.example.com.key key.pem
  echo ink.example.com > host
  ```

  lego supports most DNS providers; see its list for the variable yours
  needs. Renew with the same command, `renew` in place of `run`, from a
  weekly systemd timer or cron job. Because of the links, OmaInk picks up each
  renewal by itself. Some routers block DNS names that point at local
  addresses ("DNS rebinding protection"); if the tablet can't find the name,
  allow your domain there.

If any of the three files is there but the set is incomplete or expired, the
pad stays off instead of falling back to plain HTTP. If a renewal goes wrong
while OmaInk is running, it keeps using the certificate it already has.
Remove the folder to go back to OmaInk's own certificate or plain HTTP.

HTTPS uses its own pairing key, so after switching, open the new address and
replace old Home Screen shortcuts.

On the iPad the tools are on the left. A two-finger tap undoes and a
three-finger tap redoes. After you've used the Pencil, fingers no longer draw,
so your palm can rest on the glass. The screen button turns the mirror of the
computer's screen on or off.

## Commands

Every action is also a command, so you can script OmaInk or bind it to keys.
Each command talks to the running copy, or starts one if it needs to.

```text
omaink [open]          start
omaink toggle          start or stop drawing
omaink draw | done     start or stop drawing
omaink visible         show or hide the ink
omaink undo | redo | clear
omaink board [white|dark|off]
omaink steady [on|off]
omaink tool <pen|calligraphy|marker|highlighter|laser|arrow|rect|ellipse|eraser>
omaink color <#hex>
omaink pad [reset]     the tablet's address; reset makes a new key
omaink pad trust [off] HTTPS with OmaInk's own certificate
omaink status          what it's doing (add --json for scripts)
omaink quit
```

Options: `--output HDMI-A-1` picks the starting screen, `--port 7777` sets the
tablet port, and `--no-pad` turns the tablet pad off.

## How it works

- The overlay is a transparent Qt Quick window on the compositor's overlay
  layer (`wlr-layer-shell`, through `layer-shell-qt`). It covers the whole
  screen, bar included. While you aren't drawing it takes no input, so clicks
  and keys go through it to your apps.
- Strokes are stored as fractions of the screen, with widths measured against
  a screen 1080 pixels high, so the same stroke lines up on the overlay and on
  a tablet of any size.
- The tablet pad is a small web page that the app serves itself over HTTP and
  a WebSocket on port 7777, or HTTPS and a secure WebSocket when a certificate
  is set up. With HTTPS, the same port still answers plain HTTP, but only to
  hand out the certificate to trust or to redirect to HTTPS. OmaInk's own
  certificates are made with the `openssl` command. The screen mirror is `grim` capturing the
  overlay's screen about five times a second.
- `src/inkrenderer.cpp` draws the ink on the computer and `src/web/pad.js`
  draws it on the tablet, using the same math. Change them together.
- Steady strokes (`src/stabilizer.cpp`) use a "pulled string" stabilizer:
  the ink follows the pen at the end of a 4-pixel string, so smaller tremor
  never reaches the stroke. `src/web/pad.js` repeats it for the tablet, where
  the Pencil's points arrive, so both screens get the same points.

## Develop

```sh
bin/build    # build/omaink
bin/test     # unit tests, offscreen (requires the openssl command for TLS fixtures)
bin/install  # package and install
```

## License

MIT. The theme and language support and the build scripts come from Omacut and
Monologue by David Heinemeier Hansson, also MIT.
