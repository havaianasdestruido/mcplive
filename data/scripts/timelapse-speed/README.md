# Timelapse / velocidade (Fase 24)

Presets de duração alvo: **curto 30s**, **mediano 1min**, **longo 3min**.
Manual: velocidade e duração total são os dois editáveis — mexer num
recalcula o outro. Força do motion blur configurável (preset padrão por
preset de duração, ou parâmetro manual 0–100), mapeada para
samples/shutter do efeito `mcplive.motionblur`.

    python3 script.py entrada.mp4 --preset curto
    python3 script.py entrada.mp4 --target-duration 45
    python3 script.py entrada.mp4 --speed 8 --motion-blur 70
    python3 script.py --self-test

Emite plano JSON (dry-run); aplicar é do runner do editor/MCP.
