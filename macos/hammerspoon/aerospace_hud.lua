-- HUD discreto no topo da tela para indicar o modo ativo do AeroSpace.
-- Recebe eventos via open -g "hammerspoon://aerospace?mode=main|service|resize|exit".
local M = {}

local STYLE = {
    textSize = 14,
    radius = 10,
    atScreenEdge = 1,
    padding = 12,
    strokeWidth = 1,
    strokeColor = { hex = "#e5ebf5", alpha = 0.55 },
    fillColor = { white = 0.09, alpha = 0.88 },
    textColor = { white = 0.96, alpha = 1.0 },
    fadeInDuration = 0.08,
    fadeOutDuration = 0.12,
}

local MESSAGES = {
    service = "AeroSpace [SERVICE]  h/v split • f cheia • t layout • r resize • ⇧Space flutuante • -/⇧- scratchpad • Enter kitty • ⇧Q fechar • ⇧T achatar • ⇧E sair • Esc voltar",
    resize  = "AeroSpace [RESIZE]  j/k/l/; ou setas (⇧ rápido) • -/= smart • 0 igualar • Esc/Enter sair",
    exit    = "AeroSpace [SAIR]  p pausar/retomar tiling • s encerrar AeroSpace • Esc/Enter cancelar",
}

local activeAlert = nil

local function hide()
    if activeAlert then
        hs.alert.closeSpecific(activeAlert)
        activeAlert = nil
    end
end

local function show(mode)
    hide()
    if not mode or mode == "" or mode == "main" then
        return
    end
    local msg = MESSAGES[mode] or ("AeroSpace [" .. string.upper(mode) .. "]  Esc voltar")
    activeAlert = hs.alert.show(msg, STYLE, hs.screen.mainScreen(), "infinite")
end

function M.setup()
    hs.urlevent.bind("aerospace", function(_, params)
        show(params and params.mode or "main")
    end)
    return M
end

return M
