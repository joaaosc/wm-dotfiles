# wm-dotfiles

Configurações análogas de gerenciamento de janelas em mosaico para **macOS (AeroSpace + Hammerspoon)** e **Gentoo Linux (i3 + utilitários X11 em C)**.

O foco é manter a mesma memória muscular e comportamento automático de mosaico entre os dois sistemas, com navegação na fileira central (`j / k / l / ;`), 10 áreas de trabalho (`1..9` e `0` para `10`), `Command` e `Alt+letra` livres no terminal, e `Caps Lock` (desligado) reservado para uso fora do gerenciador de janelas.

---

## Prévia (macOS)

**Mosaico automático com gaps de 6 px (sem bordas extras):**

![Mosaico AeroSpace no macOS](docs/assets/macos-tiling.png)

**HUD discreto do modo `service` (`⌥/`) via Hammerspoon:**

![HUD do modo service do AeroSpace](docs/assets/macos-service-hud.png)

---

## Mapa de atalhos

| Ação | Gentoo Linux (i3) | macOS (AeroSpace) |
|---|---|---|
| Mudar foco | `Super + j/k/l/ç` (ou setas) | `⌥ + j/k/l/;` |
| Mover janela | `Super+Shift + j/k/l/ç` | `⌥⇧ + j/k/l/;` |
| Áreas de trabalho `1..10` | `Super + 1..9, 0` | `⌥ + 1..9, 0` |
| Enviar janela para `1..10` | `Super+Shift + 1..9, 0` | `⌥⇧ + 1..9, 0` |
| Ciclar layout (tile ↔ abas) | `Super+F11` / `Super+Ctrl+Tab` | `⌥ + Space` |
| Flutuante / mosaico (tile) | `Super+Shift + Space` | `⌥⇧ + Space` |
| Igualar tamanhos dos tiles | — | `⌥ + =` |
| Alternar workspace anterior | — | `⌥ + Tab` |
| Entrar no modo `service` | — | `⌥ + /` |
| Direção lado a lado / vertical | `Super + h` / `Super + v` | `⌥/` → `h` / `v` (`⌃+j/k/l/;` agrupa com vizinha) |
| Tela cheia | `Super + f` | `⌥/` → `f` (`⇧f` nativa macOS) |
| Scratchpad (guardar / mostrar) | `Super+Shift+-` / `Super+-` | `⌥/` → `⇧-` / `-` |
| Redimensionar (`resize`) | `Super + r` | `⌥/` → `r` |
| Abrir terminal | `Super + Return` | `⌥/` → `Enter` (Kitty) |
| Fechar janela | `Super+Shift + q` | `⌥/` → `q` ou `⇧Q` |
| Recarregar configuração | `Super+Shift + c` | `⌥/` → `⇧C` ou `⇧R` |
| Pausar / sair | `Super+Shift + e` | `⌥/` → `⇧E` (`p` pausa, `s` encerra) |

> No macOS, apenas `⌥ + j/k/l/;`, `⌥ + 1..0`, `⌥ + Space`, `⌥⇧ + Space`, `⌥ + =`, `⌥ + Tab` e `⌥/` ficam no modo normal. Todas as demais combinações (`⌘`, `⌃`, `⌥+Setas`, `⌥]`/`⌥\`, `⌥+b/f/d/p/t/c/.` e `Caps/Hyper`) seguem livres para o sistema, terminal e editor.

---

## Estrutura

```text
wm-dotfiles/
├── macos/
│   ├── aerospace/
│   │   ├── aerospace.toml          # Configuração principal (config-version = 2)
│   │   └── scripts/
│   │       ├── layout-cycle        # Cicla h_tiles -> v_tiles -> h_accordion -> v_accordion
│   │       ├── scratchpad          # Emulação de scratchpad via workspace oculto
│   │       └── notify-mode         # Envia o modo atual para o HUD do Hammerspoon
│   └── hammerspoon/
│       └── aerospace_hud.lua       # Banner discreto no topo (modos e layout atual)
└── linux/
    └── i3/
        ├── config                  # Configuração principal do i3 (ABNT2, Mod4/Super)
        ├── i3status.conf           # Configuração do i3status
        ├── layout-cycle            # Cicla splith -> splitv -> stacking -> tabbed
        ├── status-wrapper.py       # Exibe estado do Caps Lock no i3bar
        ├── Makefile                # Compila os 3 utilitários X11 em C
        └── src/
            ├── caps_guard.c        # Trava Caps Lock (Hyper_L) com liberação via F7 (2 s)
            ├── clip_manager.c      # Mantém clipboard X11 ativo após fechar a janela
            └── input_helper.c      # Touchpad, scroll no numpad e auto-repeat adaptativo
```

---

## Instalação

### macOS (AeroSpace + Hammerspoon)

```bash
brew install --cask nikitabobko/tap/aerospace
brew install --cask hammerspoon # opcional: HUD visual dos modos e layouts

mkdir -p ~/.config/aerospace ~/.hammerspoon
cp macos/aerospace/aerospace.toml ~/.aerospace.toml
cp macos/aerospace/scripts/* ~/.config/aerospace/
chmod +x ~/.config/aerospace/*

# Opcional: HUD de modos e layouts no Hammerspoon
cp macos/hammerspoon/aerospace_hud.lua ~/.hammerspoon/
# Adicione no ~/.hammerspoon/init.lua:
#   require("aerospace_hud").setup()
```

Ajustes recomendados no macOS para evitar conflitos com o AeroSpace:

```bash
# Agrupar janelas por app no Mission Control
defaults write com.apple.dock expose-group-apps -bool true
# Desligar encaixe automático por arraste nas bordas do próprio macOS
defaults write com.apple.WindowManager EnableTilingByEdgeDrag -bool false
defaults write com.apple.WindowManager EnableTopTilingByEdgeDrag -bool false
defaults write com.apple.WindowManager EnableTilingOptionAccelerator -bool false
# Desligar animações lentas de abertura de janela
defaults write NSGlobalDomain NSAutomaticWindowAnimationsEnabled -bool false
killall Dock
```

### Gentoo Linux (i3)

```bash
mkdir -p ~/.config/i3
cp linux/i3/config linux/i3/i3status.conf linux/i3/layout-cycle linux/i3/status-wrapper.py ~/.config/i3/
chmod +x ~/.config/i3/layout-cycle ~/.config/i3/status-wrapper.py

# Compilar e instalar caps-guard, clip-manager e input-helper
make -C linux/i3 install
```

Dependências de compilação dos utilitários X11 em C: `libX11`, `libXfixes`, `libXi`, `libXtst`.
