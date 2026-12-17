# XRecomp — problemas restantes

Lista definida por Cleilton em 2026-12-16, depois de confirmar no aparelho
que os glitches gráficos sumiram na v31 (Vulkan (HakuX) + Turnip).
Trabalhamos um de cada vez, nesta ordem; um item só sai da lista quando
o teste dele no aparelho provar a correção.

## Pendentes

- [ ] **1. Desempenho — quedas grandes de FPS durante a gameplay.**
  Em andamento na v32 (não resolvido). Evidência atual: gameplay entre
  25 e 27 fps no log da v30 e relato de quedas grandes no teste da v31.
  Observação de Cleilton em 2026-12-16: as quedas acontecem às vezes ao
  disparar a arma. Auditoria da v32 achou a compilação assíncrona de
  shaders desligada no caminho HakuX apesar da opção ligada (log v30:
  shell effective=on, renderizador "asynchronous off, prebuild off";
  61 pipelines síncronas, 1.245 ms no total, máx. 41,5 ms). Critério de saída: mesma cena, FPS
  estável sem quedas grandes no overlay e no log, sem regressão dos
  glitches corrigidos (quadro atrasado, polígono gigante, quadro
  incompleto).
- [ ] **2. Estalo no áudio (crackling).**
  O anti-estalo entrou na v17 e o log da v30 não mostrou underruns na
  janela analisada, mas Cleilton continua ouvindo o estalo. Critério de
  saída: teste de escuta dele sem estalo, com contadores de áudio do log
  coerentes.
- [ ] **3. Lossless Scaling (gerador de quadros) não funciona.**
  Descobrir por que a geração de quadros não entra em ação no caminho
  Vulkan (HakuX). Critério de saída: multiplicação de quadros visível no
  overlay/log com o LSFG ligado, sem quebrar imagem nem desempenho.
- [ ] **4. Save state não salva nem carrega.**
  Relato de Cleilton em 2026-12-16: toda tentativa diz que não é
  permitido naquele ponto do jogo, tanto para salvar quanto para
  carregar. Investigação/correção na v32, sem declarar resolvido.
  Critério de saída: salvar e recarregar um save state manual
  durante a gameplay, voltando ao mesmo ponto, provado no aparelho.
- [ ] **5. Overlay de FPS em placa militar como aprovado.**
  Cleilton relatou em 2026-12-16 que o contador aprovado (Opção 2 —
  Placa militar: placa escura oliva/preta, borda esquerda dourada, FPS
  grande, "FPS" dourado espaçado, ms à direita, linha Média/Mín/API)
  não está implementado como na prévia. Ajuste de Cleilton em
  2026-12-16: mesmo formato e cores da placa, mas TODO o texto amarelo
  na cor do "FPS" (número, ms e linha Média/Mín/API, sem texto branco);
  referência `xrecomp-placa-militar-arredondada.png`; cantos arredondados, estilo meio arredondado pedido por Cleilton em 2026-12-16 22:10. Correção na v32, sem
  declarar resolvido. Critério de saída: placa visível nesse formato,
  texto todo amarelo, durante a gameplay no Vulkan (HakuX), provado no
  aparelho.

## Resolvidos (provados no aparelho)

- [x] Tela preta da missão nos jogos recompilados (v14, correção genérica).
- [x] Turnip não aplicado aos jogos Xbox / ausência de Vulkan (v17+).
- [x] Glitches gráficos no Vulkan (HakuX) + Turnip (v31, confirmado por
  Cleilton em 2026-12-16: "os glitches gráficos sumiram").

## Confirmação pendente (não é problema confirmado)

- FPS exato com o lock da v31 ainda não foi relatado; o item 1 mede isso.
