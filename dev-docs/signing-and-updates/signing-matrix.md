<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Matriz de assinatura por plataforma

Alvo da 2.0; nenhum item abaixo está implementado nesta árvore. Mecanismos
são os padrão de cada plataforma — a escolha fina (provedor de certificado,
serviço de timestamp, ferramenta) é decisão de implementação registrada
quando for feita, não inventada aqui.

| Canal | Assinatura esperada | Verificação do usuário |
|---|---|---|
| Linux AppImage | Assinatura embutida do AppImage (GPG) + SHA-256 publicado nas notas | `appimagetool --validate` / conferência do checksum |
| Linux Flatpak | Assinatura do repositório Flatpak (OSTree/GPG) de quem publica | O próprio Flatpak recusa repositório/artefato inválido |
| Linux Snap (se existir) | Assinatura da Snap Store | Gerenciada pela loja; nada a fazer no app |
| Windows instalador | Authenticode no instalador **e** nos executáveis (`mcplive.exe`, render), com timestamp | SmartScreen/assinatura digital nas propriedades do arquivo |
| Windows MSIX (se for o canal) | Assinatura do pacote MSIX | Instalador do Windows valida antes de instalar |
| macOS `.dmg`/`.app` | Developer ID Application + hardened runtime + notarização Apple, ticket grampeado | Gatekeeper aceita sem contorno; `spctl`/`codesign --verify` para quem confere |

Notas de realidade herdadas das receitas atuais: o bundle macOS hoje é
`Kdenlive.app` com entitlements mínimos (`kdenlive.entitlements`, só
microfone) e a receita declara "not proven"; no Windows nem o comportamento
do stdio `--mcp` em executável GUI foi provado. Assinatura entra **depois**
do bring-up de cada plataforma (Fases 11–12), sobre o binário já renomeado
para MCPLive — assinar antes do rename é pagar duas vezes.

## Custódia e ciclo de vida das chaves

- Inventário: cada chave/certificado com dono nomeado, onde vive (cofre de
  CI/HSM/token físico), quem pode usar, validade e data de renovação com
  lembrete antes do vencimento — certificado vencido no dia da release é
  falha de processo, não azar.
- Acesso mínimo: assinar é passo separado do build, só no pipeline de
  release (a07), com registro de qual artefato foi assinado por qual versão
  da chave. Chave nunca em repositório, nunca em variável de ambiente de
  desenvolvimento, nunca compartilhada por chat/e-mail.
- Comprometimento: plano escrito de revogação por plataforma, rotação da
  chave, aviso aos usuários e republicação dos artefatos afetados com versão
  nova. Se a chave do manifesto de update vazar, o canal de update é
  desligado até a rotação — cliente antigo não deve aceitar manifesto
  assinado com chave revogada quando houver mecanismo para isso.
- Publicar para verificação: checksums nas notas de cada release,
  fingerprint da chave GPG e identidade do certificado em página estável do
  site (a01), com histórico de rotações.

## Além da assinatura

Assinatura prova origem, não qualidade. Junto dela, por release: lista de
componentes/licenças (SBOM ou equivalente) e registro de proveniência do
build (commit, ambiente, versões de Qt/KF/MLT/FFmpeg) — o mínimo para um
usuário técnico reproduzir ou auditar o que baixou.
