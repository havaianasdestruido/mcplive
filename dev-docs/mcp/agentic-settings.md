<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Settings do modo agêntico (Fase 19)

Onde moram as preferências do modo agêntico ao vivo — ligado/desligado,
velocidade da apresentação, follow-cam e cores dos agentes — e como o
resto da Fase 19 deve consumi-las. O guia do usuário é
`agentic-mode.md`; o servidor MCP na GUI é `gui.md`; permissões são
`security.md`. Implementação: `src/mcp/agenticsettings.h/.cpp`
(`Mcp::AgenticSettings`).

## Desligado por padrão, e ligar não concede nada

O modo agêntico é **opt-in**: `enabled` nasce `false`. Essa setting é
só de *apresentação* (cursor fantasma, destaques, follow-cam, painel).
Em particular:

- Ligar o modo agêntico **não** liga o servidor MCP da GUI
  (`mcpEnabled`, opt-in separado), **não** muda `mcpPermissionMode` e
  **não** amplia roots. Modo agêntico ligado com servidor desligado
  não mostra nada — não há agente.
- Desligar o modo agêntico **não** desconecta clientes nem pausa
  mutações: o agente continua editando pela GUI, só que invisível,
  como na Fase 3. Para parar o agente, use a pausa (gate entre passos)
  ou desligue o MCP/desconecte os clientes.
- Nenhuma setting daqui altera o que uma tool pode fazer. Velocidade,
  follow e cor são cosméticos; a animação é replay visual do que já
  foi aplicado e nunca atrasa nem bloqueia a mutação.

## As settings

Persistidas no grupo KConfig `mcp` (o mesmo de `mcpEnabled` e
`mcpPermissionMode`), lidas/escritas direto via `KConfigGroup` — o
mesmo padrão com que `permissions.cpp` lê `mcpPermissionMode` —, então
funcionam mesmo antes de existirem entradas no
`kdenlivesettings.kcfg`.

| Chave | Tipo | Padrão | Significado |
|---|---|---|---|
| `mcpAgenticEnabled` | Bool | `false` | Mostra o agente trabalhando na janela. |
| `mcpAgenticSpeedMode` | String | `real-time` | `real-time`, `accelerated` ou `instant`. |
| `mcpAgenticSpeedFactor` | Double | `2.0` | Multiplicador do modo `accelerated`, clamp `[0.25, 8]`. Guardado também nos outros modos. |
| `mcpAgenticFollowMode` | String | `gentle` | `off`, `gentle` (rola só quando o alvo sai/encosta na borda) ou `center` (mantém o alvo centrado). |
| `mcpAgenticFollowPauseOnManualInput` | Bool | `true` | Scroll/zoom/edição manual suspende o follow em vez de brigar pelo viewport. |
| `mcpAgenticFollowResumeDelayMs` | Int | `4000` | Tempo de suspensão do follow após input manual; clamp `[0, 60000]`, `0` retoma no próximo passo. |
| `mcpAgenticColorMode` | String | `automatic` | `automatic` (paleta por agente), `single` (uma cor para todos) ou `high-contrast` (preto/branco contra o fundo). |
| `mcpAgenticAccentColor` | String | `#0072b2` | Cor do modo `single` e acento de fallback. |
| `mcpAgenticAgentColors` | String (JSON) | `{}` | Overrides por agente: objeto `chave-do-cliente -> #rrggbb`, no máximo 64. |
| `mcpAgenticShowGhostCursor` | Bool | `true` | Cursor fantasma do agente. |
| `mcpAgenticShowHighlights` | Bool | `true` | Destaque do clipe/frame alvo. |
| `mcpAgenticShowAgentLabels` | Bool | `true` | Nome/ação junto ao cursor. |
| `mcpAgenticShowPanelOnEnable` | Bool | `true` | Abre o painel do agente ao ligar o modo. |
| `mcpAgenticHighlightOpacity` | Double | `0.35` | Opacidade do preenchimento do destaque, clamp `[0.05, 1]`. |

Tudo que vem do disco ou de JSON é sanitizado: nome de enum
desconhecido volta ao padrão (com `qWarning`), número fora da faixa é
clampado (`NaN`/infinito viram o padrão), cor inválida vira o padrão
ou é descartada do mapa de overrides, chave de override é aparada,
limitada a 128 caracteres imprimíveis sem espaço. Config editada na
mão ou de uma versão futura não deixa a apresentação em estado
indefinido.

### Velocidade

Três regimes, conforme o PLAN.md da Fase 19:

- **`real-time`** (padrão): durações nominais, fator efetivo `1`.
- **`accelerated`**: durações divididas por `mcpAgenticSpeedFactor`.
- **`instant`**: sem animação, estado final direto. O fator efetivo é
  o sentinela `-1` (`kInstantSpeedFactor`), o mesmo `<= 0` que o
  painel do agente e o cursor fantasma já tratam como instantâneo.

Consumidores não devem reimplementar a regra: usem
`effectiveSpeedFactor()` e `animationDurationMs(baseMs)` (0 no
instantâneo, `base/fator` com mínimo de 1 ms nos demais). Quem tem
fila própria de apresentação (pacing) mapeia `real-time`/`accelerated`/
`instant` para o modo equivalente e `speedFactor()` para o fator — o
padrão de fator aqui é `2×`; se o pacing mantiver outro padrão interno,
a setting é quem manda depois da integração.

### Follow

`gentle` é o padrão porque o objetivo é *ver* o agente sem perder o
lugar onde o humano estava: a vista só rola quando o alvo sai da área
visível (ou encosta na borda). `center` é para demonstração/gravação.
Com `followPauseOnManualInput` ligado (padrão), qualquer scroll, zoom
ou edição manual suspende o follow por `followResumeDelayMs`; ele só
volta no passo seguinte do agente depois do prazo — nunca puxa a vista
no meio de um gesto do usuário. `off` desliga de vez; o cursor e os
destaques continuam aparecendo onde estiverem.

### Cores

- **`automatic`**: paleta Okabe–Ito de 8 matizes distinguíveis sob
  daltonismo comum (preto trocado por cinza médio para sobreviver ao
  tema escuro), ordenada para os primeiros agentes diferirem ao
  máximo: `#0072b2`, `#d55e00`, `#009e73`, `#e69f00`, `#cc79a7`,
  `#56b4e9`, `#f0e442`, `#999999`. Slot acima de 7 repete a paleta
  (a identidade completa — forma, iniciais, padrão — é do registro de
  identidade; cor sozinha nunca identifica um agente).
- **`single`**: todos os agentes em `mcpAgenticAccentColor`. Útil para
  gravação com identidade visual própria.
- **`high-contrast`**: preto ou branco, o que contrastar com o fundo
  real da timeline — passe o fundo para `colorForAgent(slot, chave,
  fundo)`; sem fundo, assume fundo claro e devolve preto.

Um override em `mcpAgenticAgentColors` **sempre vence**, em qualquer
modo: é uma escolha explícita do usuário para aquele agente. A chave é
uma chave estável do cliente (a mesma usada para recuperar identidade
na reconexão), nunca o nome de exibição, que é texto não confiável do
`clientInfo` e pode mudar. `setAgentColorOverride(chave, QColor())`
limpa o override; cor inválida na leitura é descartada, não vira
preto silencioso.

## API para quem integra

```cpp
#include "mcp/agenticsettings.h"

auto &settings = Mcp::AgenticSettings::instance(); // thread da GUI
if (settings.enabled()) { /* mostrar overlay/painel */ }
connect(&settings, &Mcp::AgenticSettings::enabledChanged, ...);
connect(&settings, &Mcp::AgenticSettings::speedChanged, ...);   // modo ou fator
connect(&settings, &Mcp::AgenticSettings::followChanged, ...);
connect(&settings, &Mcp::AgenticSettings::colorsChanged, ...);
connect(&settings, &Mcp::AgenticSettings::visibilityChanged, ...);
connect(&settings, &Mcp::AgenticSettings::changed, ...);        // qualquer uma
```

- Setters persistem na hora (escrita + `sync`) e só emitem sinal em
  mudança real. Quem dirige um slider deve usar `setAutoSave(false)`,
  atualizar à vontade e chamar `save()` no fim. Com auto-save desligado
  as mudanças são só da sessão até o `save()` — é assim que um override
  de CLI/demo deve ser aplicado, sem virar preferência gravada do
  usuário sem ele pedir.
- `reload()` relê do disco (ex.: página de configurações externa
  escreveu as mesmas chaves) emitindo os sinais do que mudou, sem
  escrever de volta por cima.
- `resetToDefaults()` volta tudo ao padrão da tabela, persistindo.
- `toJson()`/`applyJson()` usam nomes snake_case (`enabled`,
  `speed_mode`, `speed_factor`, `follow_mode`,
  `follow_pause_on_manual_input`, `follow_resume_delay_ms`,
  `color_mode`, `accent_color`, `agent_colors`, `show_ghost_cursor`,
  `show_highlights`, `show_agent_labels`, `show_panel_on_enable`,
  `highlight_opacity`, mais o derivado somente-leitura
  `effective_speed_factor`). `applyJson` é parcial e atômico: valida
  tudo antes de aplicar qualquer coisa, chave desconhecida é erro
  (typo não passa calado) e o erro nomeia a chave. Serve para
  `app_status`, uma futura tool de settings e testes.
- Testes constroem a própria instância sobre um `KSharedConfig` de
  arquivo temporário; o singleton é só para a GUI e deve ser tocado
  primeiro na thread da GUI.

### Fiação pendente (fora desta posse)

1. `src/mcp/CMakeLists.txt`: adicionar `mcp/agenticsettings.cpp` à
   lista `kdenlive_SRCS` (o automoc cuida do `Q_OBJECT`). Requer
   KF6Config, que a camada MCP já usa (`permissions.cpp`).
2. Página/ação de UI: toggle do modo agêntico + velocidade + follow +
   cores, escrevendo nesta classe (não direto no KConfig, para os
   sinais saírem). Se a página usar o sistema de settings do
   Kdenlive, adicionar ao grupo `mcp` do `kdenlivesettings.kcfg`
   entradas com os nomes/tipos/padrões da tabela acima — os dois
   caminhos leem as mesmas chaves.
3. Consumidores: overlay/cursor lê `enabled`, `showGhostCursor`,
   `showAgentLabels` e `effectiveSpeedFactor()`; destaques leem
   `showHighlights`/`highlightOpacity()`; follow-cam lê
   `followMode()` + pausa/retomada; painel lê/escreve velocidade e
   abre conforme `showPanelOnEnable()`; identidade/cor usa
   `colorForAgent()` como fallback e respeita os overrides.
4. Opcional: expor `toJson()` como `agentic_settings` no
   `app_status`, para o cliente saber se está sendo assistido e em
   que velocidade — leitura apenas; mudar settings continua sendo
   ação do humano na janela, não uma tool do agente.

## Testes sugeridos

Instância sobre config temporária, sem GUI: padrão é tudo da tabela
(com `enabled == false`); round-trip setter → nova instância lê o
mesmo; enum/cor/número inválidos no arquivo caem no padrão/clamp;
`effectiveSpeedFactor()`/`animationDurationMs()` nos três regimes;
`applyJson` parcial válido, atômico no inválido e rejeitando chave
desconhecida; override vence nos três modos de cor e some com cor
inválida; `resetToDefaults()`; sinais emitidos uma vez por mudança e
nenhuma sem mudança; `setAutoSave(false)` não toca o arquivo até
`save()`.
