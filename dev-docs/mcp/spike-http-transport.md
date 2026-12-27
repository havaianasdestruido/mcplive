<!--
SPDX-FileCopyrightText: 2026 The mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Spike: transporte HTTP do MCP — QTcpServer mínimo vs. módulo Qt HttpServer

Fase 0 do `PLAN.md` (§3.2C, §9). Pergunta: o endpoint Streamable HTTP
(loopback, com token) deve ser implementado na mão sobre `QTcpServer` ou
usando o módulo **Qt HttpServer** (`QHttpServer`)?

## TL;DR / decisão recomendada

**QTcpServer mínimo, implementado neste spike em
`src/mcp/transport/httptransport.h/.cpp`.** O subconjunto de HTTP que o MCP
precisa (um POST JSON, resposta JSON única ou — numa fase seguinte — stream
SSE, meia dúzia de status codes) é pequeno e está sob nosso controle de
segurança; o módulo Qt HttpServer traria uma dependência nova (add-on,
GPL-3.0/comercial, sem opção LGPL), com disponibilidade não confirmada nos
canais que o Kdenlive usa para empacotar (Craft/AppImage/Windows/macOS e
runtime Flatpak KDE), para entregar principalmente coisas que não usamos
(roteamento, HTTP/2, WebSockets). A interface `Mcp::HttpTransport` isola a
escolha: trocar depois é reescrever um arquivo, não o transporte inteiro.
Gatilhos para revisitar estão no fim deste documento.

## Atualização Fase 1 (sessão legacy + versão + headers de resposta)

Implementado sobre o esqueleto da Fase 0, sem acoplar ao `Server` (stdio não
tem sessão; quem decide é o transporte ao ver o método no corpo do POST):

- **Sessão legacy**: POST com método JSON-RPC `initialize` cunha um UUID,
  devolvido no header `Mcp-Session-Id` da resposta — só se a resposta for
  resultado; erro JSON-RPC (ou notificação) descarta a sessão sem anunciar.
  POST seguinte com `Mcp-Session-Id` desconhecido/terminado → `404` (spec:
  cliente deve re-inicializar; um novo `initialize` carregando o id morto é
  aceito e cunha id novo). POST **sem** o header é aceito: a era modern
  (2026-07-28) é stateless e nunca inicializa, e a autenticação continua
  sendo o bearer token — session id é correlação, não credencial.
- **DELETE** com `Mcp-Session-Id` válido encerra a sessão → `202` sem
  corpo, sem despachar ao Server. Sem header → `400`; id
  desconhecido/terminado → `404`. **GET continua `405`** (`Allow: POST,
  DELETE`): stream SSE standalone segue fora, é fase posterior.
- **`MCP-Protocol-Version`** presente é validado contra as revisões
  faladas (`2025-03-26`, `2025-06-18`, `2025-11-25`, `2026-07-28`);
  qualquer outra → `400` listando as suportadas. Valor válido é ecoado na
  resposta. Duplicados de `Mcp-Session-Id`/`MCP-Protocol-Version` entram
  na lista de headers duplicados recusados (`400`).
- **`sendResponse` ganhou overload com headers extras**
  (`QList<QPair<QByteArray,QByteArray>>`), mantendo o original. Headers
  malformados (nome não-token, CR/LF/controles no valor, valor > 4 KiB) e
  nomes do transporte (`Content-Length`, `Content-Type`, `Connection`,
  `Cache-Control`, `Mcp-Session-Id`, `MCP-Protocol-Version`) são
  descartados com `qWarning` — só o transporte anuncia sessão/versão.
- Sessões vivas são limitadas a 64 (a mais antiga é despejada; o próximo
  request dela recebe o `404` da spec e re-inicializa). Sem expiração por
  tempo: sessão morre por DELETE, despejo ou `close()` do transporte.
  Sessão cunhada para um `initialize` cuja resposta nunca saiu (timeout/
  desconexão) é removida sem ter sido anunciada.

Validação: compile-check isolado (Qt 6.12.1 do container Arch,
`-fno-exceptions -DQT_NO_KEYWORDS -Wall -Wextra`, só QtCore/Network) e
smoke test standalone (servidor mínimo + cliente Python, 19 casos:
401/403/405, ciclo de vida completo da sessão, versões, headers extras
sanitizados, duplicados) — tudo verde.

## O que foi implementado (esqueleto da Fase 0)

`Mcp::HttpTransport` sobre `QTcpServer`, conforme o contrato da Fase 0
(`listen(port, bearerToken)`, sinal `messageReceived(message, requestId)`,
slot `sendResponse(requestId, message)`; acréscimos aditivos: `close()` e
`serverPort()`, este último para porta efêmera `0` ser utilizável/testável).

Comportamento:

| Situação | Resposta |
|---|---|
| Bind | só `127.0.0.1` (`QHostAddress::LocalHost`); não há parâmetro para abrir mais |
| Token vazio em `listen()` | recusa subir (endpoint nunca nasce sem auth por acidente) |
| `Host` ausente ou não-loopback (`localhost`, `127.0.0.1`, `[::1]`, porta opcional) | `403` (anti-DNS-rebinding) |
| `Origin` presente e não-loopback, ou `Origin: null` | `403` |
| Sem `Authorization: Bearer <token>` válido (comparação em tempo constante) | `401` + `WWW-Authenticate: Bearer` |
| GET (stream SSE standalone) e demais métodos ≠ POST/DELETE | `405` + `Allow: POST, DELETE` — SSE é fase posterior |
| DELETE com `Mcp-Session-Id` válido / sem header / id morto | `202` (encerra a sessão) / `400` / `404` |
| POST `initialize` | cunha sessão UUID, header `Mcp-Session-Id` na resposta de sucesso |
| POST com `Mcp-Session-Id` desconhecido/terminado | `404` (cliente re-inicializa) |
| `MCP-Protocol-Version` presente e não suportada | `400` listando as revisões suportadas |
| Path ≠ `/mcp` e ≠ `/` | `404` |
| `Content-Type` ≠ `application/json` | `415` |
| `Accept` sem `application/json`/`*/*` | `406` |
| `Transfer-Encoding` presente (chunked de request não implementado) | `501` |
| Sem `Content-Length` / malformado / duplicado (idem Host/Origin/Auth/Content-Type) | `411` / `400` |
| Headers > 16 KiB ou > 100 headers | `431` |
| Corpo > 16 MiB | `413` |
| JSON inválido | `400` com erro JSON-RPC `-32700`, `id: null` |
| JSON válido mas não-objeto (batch não faz parte do MCP) | `400` com `-32600` |
| POST válido | emite `messageReceived`; `sendResponse` com objeto → `200 application/json`; com objeto vazio → `202` sem corpo (convenção para notificação JSON-RPC) |
| Request incompleto por > 30 s | `408` |
| Handler sem responder por > 300 s | `504` |
| > 32 conexões simultâneas | `503` nas excedentes |
| `Expect: 100-continue` | honrado após validar os headers |

Uma requisição por conexão, `Connection: close` sempre, sem keep-alive nem
pipelining (bytes extras são descartados). Logs via `qWarning` sem token nem
corpo. **SSE não está implementado nesta fase**: a resposta a um POST é um
JSON único ou `202`. Quando o progress/streaming entrar (Fase 1/6), sobre
`QTcpSocket` isso é `Transfer-Encoding: chunked` +
`Content-Type: text/event-stream` escritos na mão — o mesmo trabalho manual
que seria necessário sobre o `QHttpServer`, que também não tem abstração de
SSE (ver abaixo).

Limitações conhecidas do esqueleto, para a integração resolver:

1. ~~Headers de resposta customizados não cabem no contrato atual.~~
   **Resolvido na Fase 1**: overload de `sendResponse` com headers extras
   sanitizados e sessão/versão anunciadas pelo próprio transporte (ver
   atualização no topo).
2. **Só IPv4 loopback (dual-bind `::1` continua pendente).** Cliente que
   resolve `localhost` para `::1` primeiro pode falhar antes de tentar
   `127.0.0.1`. O `PLAN.md` §3.2C fala em `127.0.0.1`/`::1`: dual-bind com
   um segundo `QTcpServer` é trivial, mas segue fora do contrato
   ("só 127.0.0.1") — decidir na integração da Fase 1 ou depois. Nota: o
   `Host: [::1]` já é aceito na validação; só falta escutar em `::1`.
3. **SSE continua fora**: nem stream standalone (GET → `405`) nem resposta
   `text/event-stream` a um POST (progresso/notificações durante uma tool
   longa). Entra quando uma fase precisar de streaming de verdade; sobre
   `QTcpSocket` é chunked escrito à mão, como já registrado abaixo.
4. **Sessão sem expiração e sem vínculo com o Server**: sessões são só do
   transporte (correlação legacy); o Server não sabe qual sessão chamou.
   Se uma fase futura precisar de estado por sessão (ex.: subscriptions),
   o `messageReceived` vai precisar carregar o session id — mudança de
   contrato a combinar, não fazer por conta própria.
5. Sem TLS (loopback + token é o desenho; HTTPS local exigiria certificado
   que cliente nenhum aceita sem configuração manual), sem HTTP/2, sem
   chunked de request, sem compressão. Nenhum cliente MCP local precisa
   disso hoje; a suíte de conformidade fala HTTP/1.1 simples.

## Comparação

### Licença

- **Qt HttpServer**: a página oficial do módulo diz "available under
  commercial licenses … In addition, it is available under the GNU General
  Public License, version 3" — ou seja, **GPL-3.0 ou comercial, sem a opção
  LGPL-3.0** que a maior parte do Qt oferece
  (https://doc.qt.io/qt-6/qthttpserver-index.html). Os headers de licença
  nos fontes confirmam o dual GPL/comercial
  (https://code.qt.io/cgit/qt/qthttpserver.git/tree/src/httpserver/qhttpserver.cpp?id=e0fa37441136aa1ca826b396aeb97726b2c04ade).
  Ressalva: a página do pacote no Arch lista também `LGPL-3.0-only` e
  `Qt-GPL-exception-1.0` entre as licenças do pacote
  (https://archlinux.org/packages/extra/x86_64/qt6-httpserver/), o que
  sugere arquivos individuais sob termos diferentes; para decidir, vale o
  termo do módulo como um todo, e qualquer adoção deveria conferir arquivo
  a arquivo.
- **Impacto no mcplive**: o fork é GPL-3.0, então **licença não bloqueia**.
  O custo é de outra natureza: linkar um módulo GPL-only fecha a porta para
  qualquer reutilização do código de transporte fora de um contexto GPL
  (ex.: propor o módulo isolado upstream, ou um bridge reaproveitável), e
  adiciona um item a mais para a revisão de licenças de cada pacote.
- **QTcpServer** é Qt Network (LGPL-3.0/GPL/comercial, como o resto da
  base): nenhum termo novo entra no projeto.

### Disponibilidade nos canais do Kdenlive

O Kdenlive empacota via Craft (AppImage, Windows `.exe`, macOS `.dmg`),
Flatpak (Flathub + nightly) e Snap — ver `dev-docs/packaging.md`.

- O Qt HttpServer é um módulo **add-on**, item separado no instalador
  oficial do Qt, não parte do pacote principal
  (https://wiki.qt.io/index.php?title=Qt_6.11_Modules&). Quem compila com
  Qt do sistema precisa do pacote separado: ele existe nas distros
  (`qt6-httpserver` no Arch Extra, `libqt6httpserver6`/`qt6-httpserver-dev`
  no Debian sid — https://packages.debian.org/source/sid/misc/qt6-httpserver
  —, SUSE — https://packagehub.suse.com/packages/qt6-httpserver/), é
  pequeno (~123 KiB de pacote no Arch) e depende de Qt WebSockets
  (build-dep `qt6-websockets-private-dev` no Debian), ou seja, arrasta
  outro módulo add-on junto.
- **Craft (AppImage/Windows/macOS)**: o Craft compila o Qt módulo a módulo
  via blueprints; **não confirmei** a existência de um blueprint
  `qthttpserver` nem sua presença nas dependências atuais do Kdenlive.
  Adotar o módulo provavelmente exige criar/ajustar blueprint e incluí-lo
  nos três pacotes — trabalho de empacotamento em três plataformas para
  ganhar um parser HTTP.
- **Flatpak**: o runtime `org.kde.Platform` traz Qt + KF6
  (https://docs.flatpak.org/en/latest/available-runtimes.html), mas
  **não confirmei** se o Qt HttpServer está dentro dele; o conteúdo se
  confere no manifesto do runtime
  (https://github.com/KDE/flatpak-kde-runtime) ou com
  `flatpak run --command=ldconfig org.kde.Platform//<branch> -p`. Se não
  estiver, o módulo teria que ser compilado dentro do manifesto do app.
- **QTcpServer**: Qt Network já é dependência transitiva hoje (o CMake pede
  `NetworkAuth`; o `renderer/` já usa Network). Nenhum canal de
  empacotamento muda. Único ajuste: declarar o componente `Network`
  explicitamente no `find_package(Qt6 …)` em vez de depender do transitivo
  — pedido de integração para quem é dono do CMake.

### Capacidade: SSE, chunked, headers

- `QHttpServer` oferece roteamento (`route()`), `QHttpServerRequest`/
  `QHttpServerResponse`, `addAfterRequestHandler()`, `setMissingHandler()`
  e `bind()` sobre `QTcpServer`/`QSslServer`/`QLocalServer`, com HTTP/2,
  HTTP/1.1 e HTTP/1.0 (https://doc.qt.io/qt-6/qthttpserver-index.html).
- Streaming de resposta existe desde o Qt 6.8 via
  `QHttpServerResponder::writeBeginChunked()` / `writeChunk()` /
  `writeEndChunked()` (o mínimo do projeto é Qt 6.10, então estaria
  disponível): https://doc.qt.io/QT-6/qhttpserverresponder.html
- **Não há abstração de SSE** em nenhum dos dois caminhos: eventos
  `text/event-stream` teriam que ser formatados na mão sobre chunked, com
  o cuidado extra de manter o `QHttpServerResponder` vivo (semântica de
  move) durante um stream longo. Sobre `QTcpSocket` o equivalente é
  escrever os chunks direto no socket que já controlamos — menos cerimônia
  para o nosso caso de um endpoint só.
- Headers arbitrários de request/response: os dois caminhos permitem
  (`QHttpHeaders` lá, parse/escrita manual aqui). O parse manual é a parte
  que precisa de disciplina — daí os limites e a recusa de duplicados no
  esqueleto.
- A própria documentação do Qt HttpServer avisa que ele "has not seen the
  same scrutiny regarding various attack vectors" e deve ser usado só em
  conexão local/rede confiável, nunca exposto à internet
  (https://doc.qt.io/qt-6/qthttpserver-index.html). O mesmo aviso vale para
  o parser manual — com a diferença de que a superfície dele é um endpoint,
  um método e um formato de corpo, auditável num arquivo só.

### Custo de dependência no CMake

- Qt HttpServer: `find_package(Qt6 REQUIRED COMPONENTS HttpServer)` +
  `target_link_libraries(… Qt6::HttpServer)`, idealmente como componente
  opcional atrás de `BUILD_MCP`, mais build-depends novos para quem
  empacota em distro e o trabalho de Craft/Flatpak acima. Se o componente
  for opcional, nasce um caminho de código a mais para testar (com/sem
  módulo); se for obrigatório, todo build do fork passa a exigir o add-on.
- QTcpServer: zero dependência nova; só explicitar `Network` no
  `find_package` existente.

### O que se perde com o manual (honestidade do spike)

Parser HTTP mantido por nós (risco de bug de framing/smuggling mitigado por
limites, duplicados recusados e um-request-por-conexão, mas é nosso),
sem HTTP/2, sem TLS via `QSslServer`, sem keep-alive, sem chunked de
request, sem WebSockets. Para um endpoint loopback autenticado que recebe
POST JSON de clientes MCP locais, nada disso é requisito hoje. Se um dia
for, a troca fica contida atrás de `Mcp::HttpTransport`.

## Decisão e gatilhos para revisitar

**Decisão: QTcpServer mínimo** (este esqueleto), sem dependência nova.

Revisitar se qualquer um destes aparecer:

1. Cliente relevante exigir HTTP/2 ou TLS no endpoint local;
2. O streaming SSE de resposta longa der problema prático no socket manual
   (backpressure, cliente que não lê) que o responder do Qt resolveria;
3. Bug de parser/framing em produção ou na suíte de conformidade — sinal
   de que o subconjunto manual deixou de ser pequeno;
4. O módulo Qt HttpServer entrar no runtime Flatpak KDE e nos blueprints
   do Craft usados pelo Kdenlive, zerando o custo de empacotamento (aí a
   balança pende para não manter parser próprio).

## Fontes

- Qt HTTP Server (visão geral, limitações/segurança, licença, CMake):
  https://doc.qt.io/qt-6/qthttpserver-index.html
- QHttpServerResponder (chunked desde Qt 6.8):
  https://doc.qt.io/QT-6/qhttpserverresponder.html
- Módulos do Qt 6.11 (add-on, item separado no instalador):
  https://wiki.qt.io/index.php?title=Qt_6.11_Modules&
- Licença nos fontes do módulo:
  https://code.qt.io/cgit/qt/qthttpserver.git/tree/src/httpserver/qhttpserver.cpp?id=e0fa37441136aa1ca826b396aeb97726b2c04ade
- Pacotes de distro: https://archlinux.org/packages/extra/x86_64/qt6-httpserver/ ·
  https://packages.debian.org/source/sid/misc/qt6-httpserver ·
  https://packagehub.suse.com/packages/qt6-httpserver/
- Runtimes Flatpak: https://docs.flatpak.org/en/latest/available-runtimes.html ·
  manifesto do runtime KDE: https://github.com/KDE/flatpak-kde-runtime
- Empacotamento do Kdenlive: `dev-docs/packaging.md` neste repositório
