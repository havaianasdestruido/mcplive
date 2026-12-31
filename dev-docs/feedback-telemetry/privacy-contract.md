<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Contrato de privacidade — telemetria opt-in do MCPLive

Este documento é normativo para qualquer implementação futura. Se o código
e este contrato divergirem, o código está errado. Hoje não há telemetria;
implementar exige cumprir todos os gates do §7 na mesma entrega.

## 1. Consentimento

- Default **off** em instalação nova, upgrade e perfil importado. Nenhuma
  migração liga telemetria.
- Opt-in só por ação humana explícita (checkbox desmarcado + texto do que
  sai, com link para este contrato), separado de qualquer outro aceite.
- Revogar é tão fácil quanto ligar, no mesmo lugar, com efeito imediato:
  para de coletar, apaga a fila local não enviada, e oferece pedir exclusão
  do já enviado (§6).
- Headless/servidor: sem GUI não há diálogo, logo **não há telemetria**,
  salvo flag explícita do operador (`--telemetry=on`, nome a definir) —
  nunca variável herdada de outro programa, nunca pedido via MCP.
- Mudança de natureza do dado (novo evento/campo) = consentimento novo.
  Correção de bug no envio, não.

## 2. O que pode sair (allowlist fechada)

Só eventos agregáveis de produto, no formato de `event.schema.json`:

| Evento | Para quê | Campos além dos comuns |
|---|---|---|
| `app_started` | saber versões/SO em uso | — |
| `mcp_session_started` | adoção dos modos | `mode` (`stdio`/`http`/`bridge`), `protocol_era` |
| `tool_call_finished` | quais tools falham | `tool` (nome do catálogo), `outcome` (`ok`/`error`/`cancelled`), `duration_bucket` |
| `render_finished` | sucesso de export | `outcome`, `duration_bucket`, `preset_family` (família, não o preset do usuário) |
| `crash_report_offered` | contar crash sem mandar dump | `outcome` (`sent`/`declined`) — o dump, se houver, é fluxo separado e manual |

Campos comuns: `schema_version`, `event`, `app_version`, `os_family`,
`arch`, `locale_language` (só a língua, ex. `pt`, sem região), e um
`install_id` **rotativo**: UUID aleatório gerado no opt-in, trocado a cada
30 dias e ao revogar/re-ligar, nunca derivado de hardware/MAC/hostname.
Serve só para não contar a mesma instalação 500 vezes; não é identidade.

Buckets, não valores exatos: duração em faixas (`<1s`, `1-10s`, `10-60s`,
`>60s`), contagens em faixas. Timestamp truncado para o **dia** (UTC).

## 3. O que nunca sai (exemplos não exaustivos)

Conteúdo e metadado de projeto/mídia (nome, caminho, título, legenda,
prompt, argumento ou resultado de tool, frame, waveform); nome de usuário,
hostname, e-mail, IP armazenado; lista de arquivos, fontes, plugins ou
modelos baixados; texto livre de qualquer tipo; stack trace com caminhos
locais; qualquer identificador de cliente MCP além da era do protocolo.
Se um dado pode identificar uma pessoa ou um trabalho, ele não é telemetria
— é vigilância com outro nome, e não entra.

## 4. Transporte e armazenamento local

- Fila local em arquivo legível pelo usuário (JSONL), teto de tamanho e
  idade (ex.: 1 MB / 14 dias; excedente é descartado, não enviado às pressas).
- Tela "ver o que seria enviado" mostra o payload exato; botão "apagar
  fila" apaga de verdade. Envio em lote, no máximo 1×/dia, só com rede já
  em uso pelo app — telemetria nunca acorda a máquina nem segura o fechamento.
- HTTPS para endpoint do projeto documentado aqui quando existir (hoje:
  nenhum; não inventar URL). Sem SDK/analytics de terceiro, sem fingerprint.
- Falha de envio não vira retry agressivo nem erro para o usuário.

## 5. Servidor, retenção e acesso

- Recebe só o schema; payload fora do schema é descartado no servidor
  também (defesa em profundidade — o validador roda dos dois lados).
- IP não é gravado (ou é truncado na borda e nunca juntado ao evento).
- Retenção: eventos crus ≤ 90 dias; depois só agregados sem `install_id`.
- Acesso: mantenedores nomeados; agregado público por release (o que
  aprendemos, em números) — quem doa dado vê o que ele virou.
- Nunca vender, compartilhar para publicidade ou cruzar com outra base.

## 6. Direitos de quem optou

Ver (fila local + descrição do enviado), revogar (§1), apagar fila, pedir
exclusão do enviado pelo `install_id` vigente, e exportar o que está na
fila. Sem conta, sem cadastro: o `install_id` rotativo é a única chave, e
perdê-lo significa que o dado antigo já é órfão por desenho — dizer isso
na tela de opt-in, sem letra miúda.

## 7. Gates para implementar (todos, na mesma entrega)

1. UI de opt-in/opt-out + preview da fila + apagar fila, testada.
2. Coletor que só aceita a allowlist, com teste que prova que campo fora
   do schema é descartado localmente (usar `validate_event.py` como oráculo).
3. Endpoint, retenção e responsável nomeados neste documento (sem placeholder).
4. `security.md` atualizado: a frase "no telemetry anywhere" só sai quando
   isto estiver verdadeiramente no ar — e vira link para este contrato.
5. Revisão de privacidade por alguém que não escreveu o coletor.
6. Kill switch remoto? **Não.** Se der problema, desliga-se no servidor
   (descartar tudo) e corrige-se em release; cliente não busca config remota.

## 8. Feedback ≠ telemetria

Relato voluntário (issue, e-mail) é texto que a pessoa escolheu escrever;
telemetria é contagem automática. Não misturar: issue não vira métrica
silenciosa, e telemetria não carrega texto livre "só um campinho".
