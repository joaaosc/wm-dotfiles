-- HUD discreto no topo da tela para indicar o modo ativo do AeroSpace
-- e avisos breves de mudança de layout.
-- Recebe eventos via:
--   open -g "hammerspoon://aerospace?mode=main|service|resize|exit"
--   open -g "hammerspoon://aerospace?toast=Mensagem"
local M = {}

local STYLE = {
    textSize = 14,
    radius = 10,
    atScreenEdge = 1,
    padding = 12,
    strokeWidth = 1,
    strokeColor = { hex = "#e5ebf5", alpha = 0.45 },
    fillColor = { white = 0.09, alpha = 0.88 },
    textColor = { white = 0.96, alpha = 1.0 },
    fadeInDuration = 0.08,
    fadeOutDuration = 0.14,
}

local MESSAGES = {
    service = "AeroSpace [SERVICE]  h/v direção • f cheia • r resize • -/⇧- scratchpad • Enter kitty • ⇧Q fechar • ⇧T achatar • ⇧E sair • Esc voltar",
    resize  = "AeroSpace [RESIZE]  j/k/l/; ou setas (⇧ rápido) • -/= smart • 0 igualar • Esc/Enter sair",
    exit    = "AeroSpace [SAIR]  p pausar/retomar tiling • s encerrar AeroSpace • Esc/Enter cancelar",
}

local modeAlert = nil
local toastAlert = nil

local function hideMode()
    if modeAlert then
        hs.alert.closeSpecific(modeAlert)
        modeAlert = nil
    end
end

local function hideToast()
    if toastAlert then
        hs.alert.closeSpecific(toastAlert)
        toastAlert = nil
    end
end

local function showMode(mode)
    hideMode()
    hideToast()
    if not mode or mode == "" or mode == "main" then
        return
    end
    local msg = MESSAGES[mode] or ("AeroSpace [" .. string.upper(mode) .. "]  Esc voltar")
    modeAlert = hs.alert.show(msg, STYLE, hs.screen.mainScreen(), "infinite")
end

local function showToast(text)
    if modeAlert then return end
    hideToast()
    if not text or text == "" then return end
    toastAlert = hs.alert.show(text, STYLE, hs.screen.mainScreen(), 0.85)
end

function M.setup()
    hs.urlevent.bind("aerospace", function(_, params)
        if not params then return end
        if params.toast then
            showToast(params.toast)
        elseif params.mode then
            showMode(params.mode)
        end
    end)
    return M
end

return M
