<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Mídia online e stock (Fase 17) — guia do usuário e do desenvolvedor

Buscar foto, vídeo e áudio de bibliotecas stock e acervos abertos,
ver a licença **antes** de baixar, baixar para o bin com o crédito
registrado no projeto e inserir na timeline sem sair do editor (GUI)
ou do MCP. Este documento é a referência única da fase: o que cada
fonte permite, como configurar a sua chave, o que a política de
licença decide e qual é o contrato para quem integra GUI/MCP.

> Estado honesto (30/12/2026): os núcleos puros (providers, política
> de licença, download seguro, créditos) e os testes de contrato
> estão entregues como patches das fatias a01–a09, a14 e a16. A tool
> MCP (a10), a GUI (a11), o cache geral (a12) e o cofre de chaves
> (a13) ainda não pousaram; onde este guia descreve botão/tool, é o
> contrato que essas fatias devem implementar, não uma tela que já
> existe. Nada aqui faz scraping: só API oficial, com a chave do
> próprio usuário.

## 1. As fontes, em uma tabela

| Fonte | O que tem | Chave | Licença típica | Baixar direto? |
|---|---|---|---|---|
| **Pexels** (a01) | foto e vídeo stock | sua, obrigatória | Pexels License: uso livre, inclusive comercial; crédito apreciado | Sim, dos hosts `images/videos.pexels.com` |
| **Pixabay** (a02) | foto e vídeo stock | sua, obrigatória | Pixabay Content License: uso livre, inclusive comercial; crédito apreciado | Sim, arquivo local (nunca hotlink permanente); busca com cache de 24h |
| **Openverse / Wikimedia** (a04) | imagem e áudio abertamente licenciados (**sem vídeo**) | opcional (sem chave o limite é apertado) | CC por item; padrão só CC0/PDM/CC BY/CC BY-SA | Sim, do host da fonte, com as travas de segurança da §4 |
| **Shutterstock** (a03) | foto e vídeo stock pago | seu token OAuth + assinatura de API | a do plano que você licenciou (standard × editorial) | Só **depois** de licenciar na sua conta; preview tem marca d'água e nunca é baixado |
| **Google** (a05) | — | — | — | **Não.** A Custom Search API fechou para novos clientes em 20/01/2026 e desliga em 01/01/2027; não há busca oficial de vídeo/stock e scraping é proibido |
| **Bing / Microsoft Web IQ** (a06) | descoberta de imagem/vídeo (referência) | sua, Azure pago | nenhuma vem no resultado | **Não.** Resultado é referência transitória com link da origem; os termos proíbem usar a mídia do resultado |
| **Yahoo** (a07) | — | — | — | **Não.** Sem API oficial desde 31/03/2016; no máximo abrir a busca manual no seu navegador |

Regra que atravessa a tabela: **resultado de buscador não licencia
nada.** Filtro de licença na página de busca também não. Um arquivo
só entra no projeto quando a licença foi conferida na origem (ou é
a licença conhecida do provider stock) e o crédito foi registrado.

## 2. Configurar a sua chave (BYOK)

Nenhuma chave vem embutida no mcplive. Cada provider usa a chave da
**sua** conta, resolvida nesta ordem:

1. variável de ambiente (preferido);
2. grupo `[OnlineResourcesKeys]` do seu arquivo de configuração do
   Kdenlive (texto puro, só seu usuário lê; mover para o KWallet é
   a fatia a13).

| Provider | Variável de ambiente | Entrada de config | Onde criar |
|---|---|---|---|
| Pexels | `MCPLIVE_PEXELS_API_KEY` | `pexels_api_key` | pexels.com/api |
| Pixabay | `MCPLIVE_PIXABAY_API_KEY` | `pixabay_api_key` | pixabay.com/api/docs |
| Shutterstock | `MCPLIVE_SHUTTERSTOCK_TOKEN` | `shutterstock_token` | developers.shutterstock.com (app + assinatura de API) |
| Openverse | `MCPLIVE_OPENVERSE_TOKEN` | `openverse_token` | api.openverse.org (app registrado; opcional) |
| Bing/Web IQ | `MCPLIVE_WEBIQ_API_KEY` | `webiq_api_key` | assinatura Azure paga (referência apenas) |

Exemplo:

```sh
export MCPLIVE_PEXELS_API_KEY="sua-chave"
export MCPLIVE_PIXABAY_API_KEY="sua-chave"
kdenlive
```

Sem a chave de um provider obrigatório, a busca **não faz requisição**
e mostra uma mensagem acionável dizendo qual variável definir e onde
criar a chave. A chave nunca é gravada no arquivo `.kdenlive`, nunca
aparece em log e nunca é devolvida a quem chama via MCP. Limites são
os da sua conta (ex.: Pexels 200 req/h; Pixabay 100 req/60s): um
`429` vira erro visível, sem retry automático nem contorno. `401/403`
significa chave rejeitada — confira a variável, não adianta repetir.

## 3. Política de licença: permitir, confirmar, recusar

Antes de qualquer download, a política (a09) classifica o item.
Editar mídia numa timeline e publicar é uso derivativo e
frequentemente comercial — é isso que molda a tabela. É política de
produto, não parecer jurídico; na dúvida, abra a página de origem.

**Permitido direto** (crédito carimbado mesmo assim):

- Pexels e Pixabay (crédito apreciado: aparece nos créditos);
- CC0 / Public Domain Mark (sem crédito exigido);
- CC BY / CC BY-SA (crédito **obrigatório**; BY-SA avisa o
  share-alike);
- Shutterstock standard já licenciado na sua conta.

**Pede confirmação explícita** (o texto mostrado é o que a
confirmação vale; via MCP, o `confirm_token` se vincula a ele):

- CC NC / BY-NC / BY-NC-SA — confirmar que o uso é não comercial;
- Shutterstock editorial já licenciado — crédito e uso editorial;
- item de buscador cuja licença **você** verificou na página de
  origem e informou;
- provider/licença desconhecidos — nunca inventamos um nome de
  licença para você.

Licenciar no Shutterstock também pede confirmação antes, mostrando
asset e tamanho, porque consome a sua assinatura. Nunca há compra
automática nem licenciamento em lote silencioso.

**Recusado** (download automatizado; importar arquivo seu
manualmente continua livre):

- CC ND / BY-ND / BY-NC-ND — a licença proíbe derivativos e editar
  para vídeo é derivativo;
- Shutterstock não licenciado (preview com marca d'água);
- Google/Bing/Yahoo sem licença verificada na origem.

O filtro padrão do Openverse já exclui NC e ND
(`license=cc0,pdm,by,by-sa`, `mature=false`). Afrouxar esse filtro
na interface passa pela mesma política: NC confirma, ND recusa.

## 4. Download seguro (o que acontece ao baixar)

O download (a08) é a única via pela qual um resultado de busca vira
arquivo local, e a ordem das checagens é o ponto:

1. **Licença primeiro.** Sem estado de licença válido (verificada,
   licenciada paga ou desconhecida confirmada por você) e sem o
   registro de crédito, nada toca rede nem disco.
2. **Guarda SSRF.** Só `https`, sem credencial na URL, porta 443.
   Providers stock: só os hosts exatos do provider. Openverse
   (arquivo no host da fonte): host público, recusando localhost,
   `.local`, IP literal/codificado e faixas privadas. Cada redirect
   é revalidado, downgrade para `http` é recusado e cabeçalhos de
   autenticação não atravessam para outro host.
3. **Destino dentro da raiz permitida.** Na GUI, a pasta que você
   escolheu; via MCP, as raízes de `MCPLIVE_MCP_ROOTS`. Nome de
   arquivo saneado, extensão compatível com o tipo (SVG é recusado:
   é documento com script, não imagem raster), arquivo existente
   nunca é sobrescrito.
4. **Tamanho, tipo e conteúdo.** Tetos por tipo (padrão 50 MB
   imagem / 200 MB áudio / 2 GB vídeo), `Content-Type` compatível e
   conferência dos primeiros bytes do arquivo. O download escreve
   em `<destino>.part` com progresso e cancelamento; falha ou
   cancelamento apaga o parcial e não importa nada.

Ao concluir, o arquivo entra no bin e o crédito é carimbado no clip
(§5). Thumbnail de busca é só prévia: o projeto nunca referencia URL
remota como mídia.

## 5. Créditos automáticos

Cada clip baixado carrega **uma** property no producer do bin:

```
kdenlive:credit = {"v":1,"provider":"pexels","provider_id":"1234",
  "title":…,"author":…,"author_url":…,"source_url":…,
  "license":"Pexels License","license_url":…,"kind":"video",
  "attribution":"appreciated"}
```

`attribution` é a força do crédito: `required` (CC BY…),
`appreciated` (Pexels/Pixabay), `not_required` (CC0) ou `unknown`
(termos não verificados — sempre aparece e gera aviso; sumir com um
crédito não verificado em silêncio é exatamente a falha que a
feature existe para evitar). Properties sobrevivem ao save/load e o
Kdenlive upstream ignora as que não conhece, então o projeto abre
no upstream normalmente. Apagar o clip apaga o crédito; baixar o
mesmo asset duas vezes não duplica linha.

Dessas properties saem três entregas regeneradas (a16), sem nada
mais persistido:

1. **Título final** — páginas curtas sem URL (ilegível em tela),
   paginadas para caber num título editável, duração sugerida por
   página; sem crédito, nenhum título vazio é criado.
2. **Descrição** — bloco pronto para colar (formato TASL do Creative
   Commons: título/autor/fonte/licença, URLs clicáveis). CC0 fica
   fora por padrão; `unknown` entra com aviso.
3. **`CREDITS.txt`** — lista tudo, inclusive CC0 (proveniência),
   agrupado por provider, com avisos. Escrita atômica.

## 6. Contrato para GUI (a11) e MCP (a10)

Quem integra não reimplementa regra nenhuma: consome os núcleos.

- **Busca** devolve, por item: thumbnail, título, autor e página do
  autor, página de origem, licença (nome + URL), força de
  atribuição e a avaliação da política (`allow` /
  `allow_with_confirmation` + texto / `deny` + motivo). Item de
  buscador vem sem `downloadUrl`, com licença vazia e atribuição
  `unknown`, rotulado como referência.
- **Download** só em `allow`, ou após confirmação vinculada ao texto
  exibido. É job com progresso e cancelamento, destino dentro da
  raiz permitida, e termina importando no bin com o crédito
  carimbado. Shutterstock: licenciar (com confirmação) antes de
  baixar; botão de importar desabilitado antes disso.
- **Chave** é campo da GUI por provider (com link de cadastro e
  aviso de custo quando houver, ex. Web IQ) e nunca volta em
  resposta MCP, log ou projeto. Provider sem API (Yahoo) não ganha
  campo de chave; no máximo um botão que abre a busca manual no
  navegador após clique explícito — o app nunca busca essa URL.
- **Créditos** ganham uma ação única (menu/botão e tool) com as três
  saídas da §5 e os avisos visíveis, nunca descartados.

Nomes sugeridos para a tool MCP (a10 decide): `media_search` e
`media_download`, mais `credits` (`list`, `description`,
`write_file`, `end_title`). Mutação segue as regras da casa:
`dry_run`, `expected_revision` e confirmação quando a política pede.

## 7. Para desenvolvedores: onde mora cada regra

| Fatia | Arquivos | Regra |
|---|---|---|
| a01 Pexels + base BYOK | `src/onlineresources/providerkeys.*`, `pexelsprovider.*`, `data/resourceproviders/pexels_*.json` | resolução de chave, allowlist, crédito |
| a02 Pixabay | `pixabayprovider.*`, `pixabay_*.json` | cache de busca de 24h (termos da API), sem hotlink |
| a03 Shutterstock | `shutterstockprovider.*`, `shutterstock_*.json` | licenciar→baixar, gate do preview |
| a04 Openverse | `openverseprovider.*`, `openverse_*.json` | licença CC por item, token opcional |
| a05 Google | (decisão; exemplo não instalado) | nenhum provider ativo |
| a06 Bing | `bingprovider.*` | referência sem download, sem cache |
| a07 Yahoo | `yahooprovider.*` | só URL manual de navegador |
| a08 Download | `mediadownload.*` | licença→SSRF→destino→caps/sniff |
| a09 Licença | `licensepolicy.*` | allow/confirm/deny + texto de confirmação |
| a14 Testes | `tests/onlineresourcestest.cpp` | contrato dos núcleos, sem rede/chave |
| a16 Créditos | `credits.*` | property `kdenlive:credit` e as 3 saídas |

Providers declarativos vivem em `data/resourceproviders/*.json`
(busca oficial, mapeamento de campos, bloco `byok`); regra que não
cabe no JSON vira núcleo puro testável em `src/onlineresources/`.
Exemplos não instalados (`*.json.example`, Google/Bing) ficam fora
do CMake de propósito: não aparecem na GUI nem viram provider por
acidente. Adição fora do MCP entra em `additions.md` (regra do
projeto), com o estado de compatibilidade upstream.

Testes: `onlineresourcestest` (Catch, C++17) cobre BYOK, allowlists,
gate do Shutterstock, buscadores sem licença, tabela da política,
`validate()` do download e as saídas de crédito — tudo com fixture
sintética. Aceite da fase continua sendo o fluxo inteiro: buscar um
clipe stock, ver a licença, baixar e inserir na timeline sem sair
do editor nem do MCP; isso só fecha com a10/a11 integradas e build
no container.
