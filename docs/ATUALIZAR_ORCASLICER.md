# Como atualizar o OrcaMartelo para uma versão nova do OrcaSlicer

O OrcaMartelo é o código do OrcaSlicer com as nossas funções por cima. Atualizar é trazer a versão nova do OrcaSlicer com `git merge` sem perder nenhuma dessas funções. Este arquivo diz o que analisar, em que ordem e como conferir.

Nos comandos, troque os valores deste exemplo:

```bash
ANTIGA=v2.5.4            # versão do OrcaSlicer que já temos
NOVA=v2.5.5              # versão que vai entrar
ATUAL=v2.5.4-custom      # nosso branch atual
NOVO=v2.5.5-custom       # nosso branch novo
```

## 1. Preciso mesmo atualizar?

O programa mostra dois avisos diferentes:

| Aviso | O que significa | O que fazer |
| --- | --- | --- |
| Versão nova do **OrcaMartelo** | Existe uma build nossa mais nova nas releases | Baixar e instalar |
| Versão nova do **OrcaSlicer** ("upstream") | O OrcaSlicer lançou algo que ainda não temos | Seguir este arquivo |

Confira qual é a última versão lançada e qual é a nossa:

```bash
git ls-remote --tags https://github.com/OrcaSlicer/OrcaSlicer.git | grep -v '{}' | sort -V -k2 | tail -5
grep SoftFever_VERSION version.inc | head -1
```

- Use só **tags** (`v2.5.5`). Um branch `release/v2.5.5` sem tag ainda não foi lançado.
- Prefira versões estáveis. `-alpha`, `-beta` e `-rc` só se você quiser testar.

**Como o aviso funciona.** O CI numera cada build como `2.5.4-build00123`. Pela regra de versões, qualquer sufixo conta como *anterior* a `2.5.4`. Por isso, ao comparar com o OrcaSlicer, o código tira o `-buildNNNNN` (`Semver::without_build_number()`, usado em `GUI_App::check_new_version_sf`). Se o aviso do OrcaSlicer aparecer mesmo com a versão certa instalada, comece por aí. As builds até a `V2.5.4-build00123` têm esse defeito.

As nossas releases são todas marcadas como *pre-release*. Com a opção **"Verificar apenas atualizações estáveis"** ligada, o programa não avisa sobre builds novas do OrcaMartelo.

## 2. Antes de mesclar: o que analisar

```bash
git fetch https://github.com/OrcaSlicer/OrcaSlicer.git refs/tags/$NOVA:refs/tags/$NOVA
git log --oneline $ANTIGA..$NOVA          # o que mudou
git diff --shortstat $ANTIGA $NOVA        # tamanho da mudança

# Arquivos alterados pelos dois lados: é aqui que mora o risco
comm -12 <(git diff --name-only $ANTIGA $ATUAL | sort) \
         <(git diff --name-only $ANTIGA $NOVA  | sort)
```

Responda a estas perguntas:

1. **O OrcaSlicer fez algo que nós já fazemos?** Se sim, decida qual versão fica. Duas correções para o mesmo problema podem se atrapalhar.
2. **Mudou algo na área das nossas funções?** Compare com o mapa da seção 3.
3. **Apagou ou renomeou uma função que usamos?** O merge não acusa isso, só a compilação.
4. **Mudou o formato 3MF, perfis ou configurações?** Projetos e perfis antigos precisam continuar abrindo.
5. **Mudou `deps/`?** O CI recompila as dependências, e a build demora bem mais.

## 3. Mapa das nossas funções

A coluna "Risco" indica a chance de conflito ou de quebra ao atualizar.

### Impressoras Anycubic

| Função | Onde fica | Risco |
| --- | --- | --- |
| Envio de impressão, ACE, cabeçalho e miniaturas do G-code | `src/slic3r/Utils/AnycubicLink.*`, `Utils/PrintHost.cpp` | Baixo |
| Janela de envio com mapeamento de slots, pré-engate e regras da Kobra X | `GUI/AnycubicPrintHostDialog.cpp`, `GUI/PrintHostDialogs.hpp` | Médio |
| Envio e mapeamento do ACE na Kobra 3 V2 com Rinkhals | `Utils/Moonraker.*` | **Alto** |
| Aba Device (página, câmera, ACE, temperaturas) | `resources/web/anycubic/`, `GUI/PrinterWebView.cpp`, `GUI/PrinterWebViewHandler.cpp` | Médio |
| Ponte local, câmera e várias impressoras ao mesmo tempo | `resources/scripts/anycubic_lan_daemon.py` | Baixo |
| MCP (assistentes de IA) | `resources/scripts/orcamartelo_mcp*.py`, `GUI/AnycubicMcpBridge.*` | Baixo |
| Central de notificações | `GUI/AnycubicNotifications.*` | Baixo |
| Sincronizar ACE na barra lateral | `GUI/Plater.cpp` | **Alto** |
| Perfis Kobra | `resources/profiles/Anycubic*` | Médio |

### Fatiamento

| Função | Onde fica | Risco |
| --- | --- | --- |
| Multiplanar e planos de corte | `libslic3r/Multiplanar.*`, `CutPlaneSegmentation.*`, `Support/SegmentSupportBounds.*`, `Gizmos/GLGizmoCutPlanes.*` e trechos em `GCode.cpp`, `Print*.cpp`, `Support/`, `Format/bbs_3mf.cpp` | **Alto** |
| Wave overhangs | `libslic3r/WaveOverhangs/`, `PerimeterGenerator.cpp`, `GCode.cpp`, `GCode/CoolingBuffer.cpp` | **Alto** |
| Torre de purga tipo 3 (Lego e caixa) e posição automática | `GCode/WipeTower2.*`, `GCode/WipeTowerEstimate.cpp`, `WipeTowerPlacement.*` | **Alto** |
| Retração longa no corte e purga da própria impressora | `GCode.cpp`, `GCode/FilamentChangeFlush.*`, `GCode/GCodeProcessor.*` | **Alto** |
| Preenchimento Spider Web e padrão abaixo do topo | `Fill/FillSpiderWeb.*`, `Fill/Fill.cpp`, `Fill/FillBase.cpp` | Médio |
| Desacelerar impressões altas | `GCode.cpp`, `PrintConfig.cpp` | Médio |
| Pincel de alisamento | `Gizmos/GLGizmoIroning.*`, `Model.*`, `PrintObject*.cpp`, `bbs_3mf.cpp` | Médio |
| Dividir para caber na mesa | `libslic3r/FitToBed.*`, `GUI/FitToBedDialog.*` | Baixo |
| Color Batching | `Utils/ColorBatching.*`, `GCode/PrintOrderLayers.*` | Baixo |
| Altura de camada por faixa | `GUI/GUI_ObjectLayers.cpp` | Médio |

### Programa

| Função | Onde fica | Risco |
| --- | --- | --- |
| Manter filamentos, cores e flush ao trocar de impressora | `PresetBundle.cpp` (`update_selections`), `Tab.cpp`, `Plater.*`, `Preferences.cpp`, `AppConfig.cpp` | **Alto** |
| Aviso de atualização próprio | `GUI/GUI_App.cpp`, `GUI/ReleaseNote.*`, `AppConfig.*`, `Semver.hpp` | Médio |
| Nome, ícones e pasta de dados separada | `version.inc`, `CMakeLists.txt`, `libslic3r.h`, `resources/images/`, `scripts/msix/` | Médio |
| Versão fora do cabeçalho pré-compilado | `libslic3r_version.h.in`, `libslic3r_version.cpp.in` | Médio |
| Tradução em português | `localization/i18n/pt_BR/OrcaSlicer_pt_BR.po` | **Alto** (conflita quase sempre, mas é simples) |
| Build só para Windows e release automática | `.github/workflows/build_all.yml`, `build_orca.yml` | Médio |

Os caminhos curtos são relativos a `src/libslic3r/` ou `src/slic3r/`. A lista completa e sempre atual sai destes comandos:

```bash
git diff --name-only --diff-filter=A $ANTIGA $ATUAL   # arquivos que nós criamos
git diff --stat --diff-filter=M $ANTIGA $ATUAL        # arquivos do OrcaSlicer que alteramos
```

## 4. Fazer o merge

Trabalhe sempre em um branch novo. O antigo fica intacto para voltar atrás.

```bash
git switch $ATUAL && git switch -c $NOVO
git merge --no-commit --no-ff $NOVA
git diff --name-only --diff-filter=U      # arquivos em conflito
```

Para resolver os conflitos:

- **Mantenha os dois lados.** Escolher um lado inteiro apaga uma função nossa ou uma correção do OrcaSlicer.
- **Entenda o motivo de cada lado** antes de juntar: `git log -p -S'trecho do código' -- arquivo`.
- **`version.inc`**: a versão (`SoftFever_VERSION`) é a do OrcaSlicer novo. `SLIC3R_APP_NAME` e `SLIC3R_APP_KEY` continuam `OrcaMartelo`, senão o programa passa a usar a pasta de dados do OrcaSlicer.
- **Tradução**: mantenha os nossos textos e os novos.
- **Perfis Anycubic**: se mudarem, aumente `version` em `resources/profiles/Anycubic.json`, senão o programa instalado não carrega os perfis novos.
- **Workflows**: não traga de volta os builds de Linux e macOS que removemos.

Inclua o branch novo no CI. Sem isso não há build nem release:

- `build_all.yml`: nas listas `branches` de `push` e de `pull_request`
- `build_orca.yml`: na condição `if` do passo "Create or Update GitHub Release"

## 5. Conferir se nada se perdeu

Este é o passo mais importante. Ele compara as nossas mudanças antes e depois do merge:

```bash
git add -A && T=$(git write-tree)
linhas() { git diff -U0 "$1" "$2" -- "$3" | grep -E '^[+-]' | grep -vE '^(\+\+\+|---)' | md5sum; }
for f in $(git diff --name-only $ANTIGA $ATUAL); do
  [ "$(linhas $ANTIGA $ATUAL "$f")" = "$(linhas $NOVA $T "$f")" ] || echo "MUDOU: $f"
done
git diff --name-only --diff-filter=D $ATUAL $T      # arquivos apagados
```

- Só devem aparecer como `MUDOU` os arquivos que você resolveu à mão e os workflows. **Explique cada um** antes de seguir.
- Um arquivo apagado precisa ter sido apagado pelo próprio OrcaSlicer.

Depois, procure o que o merge não enxerga:

```bash
# Funções que o OrcaSlicer removeu ou mudou: veja se o nosso código ainda usa
git diff $ANTIGA $NOVA -- 'src/*.hpp' | grep -E '^-[^-].*\('

# Marcas de conflito esquecidas
grep -rnE '^(<<<<<<<|>>>>>>>)' src localization resources/profiles tests version.inc
```

Cuidado especial com `SoftFever_VERSION`: aqui ele é uma função, não um texto fixo. Código novo do OrcaSlicer que o cole em outro texto (`"v" SoftFever_VERSION`) não compila; use `std::string("v") + SoftFever_VERSION`.

## 6. Testar

**Automático, antes de enviar:**

```bash
python3 -m unittest discover -s tests/python                  # ponte, câmera e MCP
python3 scripts/orca_profile_tool.py check                    # perfis
msgfmt --check-format --check-header -o /tmp/pt.mo \
  localization/i18n/pt_BR/OrcaSlicer_pt_BR.po                 # tradução
```

O CI só compila para Windows. Ele não abre o programa nem imprime.

**No programa, com a build pronta:**

- [ ] Abre com o nome OrcaMartelo, a versão certa e as suas impressoras e perfis
- [ ] Não avisa que o OrcaSlicer da mesma versão é mais novo
- [ ] Um projeto 3MF antigo abre com as mesmas cores e configurações
- [ ] Trocar de impressora com um modelo na mesa mantém cores e flush (com a opção ligada)
- [ ] Sincronizar o ACE traz materiais e cores
- [ ] Aba Device: estado, temperaturas e câmera das duas impressoras
- [ ] MCP lista as duas impressoras e devolve a imagem da câmera
- [ ] Fatiar com torre tipo 3, retração longa no corte e as funções que você usa

**Na impressora, com uma peça pequena de duas cores:**

- [ ] Kobra 3 V2 (Rinkhals): cada cor sai do slot escolhido
- [ ] Kobra X: nivela e começa com o filamento certo, inclusive sem usar o filamento 1
- [ ] Fique por perto na primeira impressão se `GCode.cpp` ou a torre de purga mudaram

## 7. Publicar

```bash
git commit                                  # descreva os conflitos e como foram resolvidos
git push -u github $NOVO
gh run list --repo locdown2311/OrcaMartelo --branch $NOVO
```

O CI cria a release `V<versão>-build<número>` com o instalador e a versão portátil. A primeira build de um branch pode recompilar as dependências; na 2.5.4 levou cerca de 2h15.

**Se der errado:** instale a build anterior pelas releases. O branch antigo continua como estava.

## 8. Histórico

Acrescente uma linha a cada atualização.

| Data | OrcaSlicer | Conflitos | Observações |
| --- | --- | --- | --- |
| 25/11/2026 | 2.5.2 | `build_all.yml`, `test_multifilament.cpp` | Branch `v2.5.2-custom` |
| 28/11/2026 | 2.5.3 | `Anycubic.json`, `GLCanvas3D.cpp`, `GLGizmosManager.cpp` | Branch `v2.5.3-custom` |
| 21/12/2026 | 2.5.4 | `GCode.cpp`, `Moonraker.hpp`, tradução pt_BR | 100 mudanças. Altura do deslocamento em "por objeto" junta as duas regras. Aviso de atualização corrigido depois do merge |
