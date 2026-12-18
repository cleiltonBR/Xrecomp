# Checklist de regressão permanente (fork cleiltonBR/Xrecomp, branch logs-compartilhar)

Regra do Cleilton (2026-12-14): toda implementação solicitada precisa continuar
disponível e aplicada nas versões futuras. Antes de entregar qualquer versão
nova, conferir item a item:

- [ ] Renderer Vulkan Xbox + seletor Automático/OpenGL/Vulkan/Software
      (global e por jogo; Auto = OpenGL; fallback Vulkan→GLES em falha)
- [ ] Driver Turnip customizado aplicado automaticamente com Renderer=Vulkan
      (hook antes da instância; log [DRIVER] selected/applied/driverName)
- [ ] Anti-estalo de áudio (buffer maior, fade-in pós-silêncio, [AUD] no heartbeat)
- [ ] Compilação assíncrona de shaders (opção global e por jogo,
      RECOMP_GPU_ASYNC_SHADERS; worker Vulkan + VkPipelineCache persistente;
      GLES worker/KHR; contadores [SHADER] gameplay vs warmup)
- [ ] Overlay FPS "placa militar" (placa verde-oliva, borda dourada, FPS
      grande, ms, média/mínimo/API) sem tampar o jogo
- [ ] Tipografia remodelada (fundo #101410, texto #f4f7f0, títulos ~21sp,
      itens ~16.5sp, descrições ~13.5sp #c2cdb8, destaques #52d66e)
- [ ] Save state salvar/recarregar funcionando (log [STATE] com tamanho,
      resultado e motivo de falha; saves antigos não corrompidos)
- [ ] Preparo de jogo acelerado (paralelismo por núcleos, log de tempos
      por etapa [PREPARE]; jogos já preparados intactos)
- [ ] Mecanismo da tela preta: LIST_POST + IDLE_RETIRE + gatilho genérico
      (storm/stuck-state), dosagem e escrita dupla do notifier
- [ ] Share de logs (Configurações › Avançado › Compartilhar logs;
      current-session.log fresco, sem descarte silencioso de arquivo grande)
- [ ] Instala por cima sem perder jogo preparado nem driver importado
      (mesmo pacote/certificado, versionCode crescente)
- [ ] Preparação completa como padrão (prepare_mode=complete): uma rodada
      constrói tudo (--all-images, -O2), sem IMPROVE/preparo em segundo plano
      durante o jogo; rápido só por escolha explícita em Configurações;
      pack.json grava prepare_mode + complete (falha nomeada, nunca fingida)
- [ ] Jogo preparado continua preparado entre atualizações do app: pack
      válido não pede repreparo por toolkit antigo (só info em Gerenciar +
      botão manual); identify mantém stamps quando só o toolkit muda
      (relink reaproveitando análise/lift/objetos); --refresh-toolkit manual
- [ ] App inteiro em português do Brasil (values-pt, todos os arquivos de
      strings; diálogos, menus, overlay e selo de shaders em PT-BR)
- [ ] Vulkan Fase 2: CAP_PIXEL, combiners completos (ICW/OCW/fatores/final/
      fog via UBO), 4 estágios com modos e q, shade modes, sem hack de
      diffuse preto (cube/volume = primeira face/fatia 2D, limitação nomeada)
- [ ] Vulkan orientação/cull: frontFace SEM inversão (superfície guest e
      framebuffer Vulkan são y-down; quem inverte é o GL, y-up) — título
      CCW 0x901 → VK_COUNTER_CLOCKWISE, CW 0x900 → VK_CLOCKWISE; cull
      0x404/0x405/0x408 → front/back/both; viewport altura positiva, sem
      flip em scissor/readback/present (teste host tests/nv2a_vk_cull);
      shade REPLACE sem depth/stencil/poly-offset; log [GPUVK] state +
      present_rt/mean_rgb/near_sat240 a cada janela (600 frames ou 10 s)
- [ ] Vulkan desempenho v21: RT amostrado direto (sem readback; feedback
      pelo guest), readback dedup por versão do RT, present host_px sem
      store no guest (writeback sob demanda/sync/save-state), cache de
      descriptor sets, mips por blit + LOD bias, shadow 0x2A–0x31 branco,
      signed só modos 1–3/presente/não-fonte-de-bump (bump lê texel cru),
      chave de textura com cube/depth/levels, linha [GPUVK] perf
      (record/fence/flushes por motivo) mantendo state/present_rt
- [ ] Seletor provado: log [RENDERER] global/jogo/efetivo/fonte/backend a
      cada lançamento Xbox, aviso ao trocar o global quando há jogo com
      renderizador próprio, placa FPS com a API efetiva, breadcrumb
      renderer=vulkan/gl/cpu/auto
- [ ] Vulkan v22 (adaptação do hakuX, fase 1; GPL-3.0-or-later, créditos
      em NOTICE/Sobre › Licenças, LICENSES/GPL-3.0.txt): feedback por
      snapshot GPU→GPU com detecção por sobreposição de span (sem
      round-trip pelo guest), targets de cor em layout GENERAL (sem
      toggle SHADER_READ↔COLOR_ATTACHMENT), barriers estreitas com causa
      no [GPUVK] perf2 (fence por motivo, record dividido, resíduo
      explícito, rp_begin por causa), clamp-to-border com a cor do título
      (VK_EXT_custom_border_color ou enum mais próximo; addr=4 contado),
      sampler sem fallback silencioso (512, bias/LOD quantizados,
      sampler_full), flush do ubuf_cache em memória não-coerente,
      CONTROL0 LOD clamp + mipmap mode do MIN filter, mips do guest
      (blit só como fallback), present_rt com green_dom_pct/max_rgb,
      heartbeat GL com braço de tempo + [GPUGL] perf2 comparável,
      captura de estado [GPUSIG] de 1 frame (Configurações › Avançado ›
      Capturar estado da GPU; gpu-state.txt no ZIP de logs)
- [ ] Vulkan (HakuX) v23 (fundação do transplante, GPL-3.0-or-later):
      opção no seletor global e por jogo (RECOMP_GPU=vulkan-hakux, PT-BR),
      tap cru em exec_word antes do fast-path de constantes (interface
      Nv2aRawBackend, registro mutuamente exclusivo, CAP_DRAW recusado até
      desenhar), contadores [GPUHAKUX] tap métodos/s por subch/classe,
      fallback explícito e logado para Vulkan atual/GLES (placa FPS mostra
      a API efetiva, nunca HakuX antes de desenhar), Turnip aplicado como
      no Vulkan, fontes vendorizadas em third_party/hakux-hle (a6183db,
      README/CMake condicional fora do build; ff_gen/psh ligados +
      self-check), host.h parcial honesto (nv2a_hakux_host.c, TODOs
      nomeados), créditos NOTICE/Sobre/Licencas
- [ ] Vulkan (HakuX) v24 (núcleo do transplante ligado, GPL-3.0-or-later):
      vendor completado (vk/display.c, tex/tex_dump.h+stub desligado,
      core/xbe.{h,c}, native/state def/sections/pbd.def + shim state.h,
      native/compat/glib), deps pinadas por SHA-256 (volk 1.4.304
      renomeado hakuxvk_, glslang 16.1.0, nv2a_vsh_cpu 561fe80, xxhash
      0.8.3; -PxbaHakux=0 volta à forma v23), núcleo inteiro compila e
      liga no Android (gnu11, CONFIG_VULKAN/HAKUX_HLE_GPU,
      HAKUX_NO_PROPS), self-checks ff_gen + glslang GLSL→SPIR-V no log,
      host.h real (loader Turnip compartilhado aberto uma vez com
      nv2a_vk.c — nunca dlopen privado do libvulkan, vblank real,
      base path por jogo RECOMP_SAVE_DIR/hakux, VA guest com recusa
      fora de RAM/contígua, regs shadow+trace, tracking sombra com
      consultas conservadoras), observe L1 (offsets DMA × topo da
      contígua, contextos DMA, fila+decoder dry-run com drops
      contados, RECOMP_HAKUX_QUEUE/DRAW), fallback logado e placa com
      a API efetiva até desenhar; decisão registrada em nv2a_hakux.c
      (executor dono do anel/GET/efeitos, tap→fila→decoder pbmode,
      supressão cirúrgica, presenter display→host_px, CAP_DRAW com
      gates)
- [ ] Vulkan (HakuX) v25 (transplante desenha, GPL-3.0-or-later):
      CAP_DRAW com presenter e sem late backend, exclusividade nos dois
      sentidos, gates de lançamento com reason= caindo no fallback v24
      exato (core ausente, RECOMP_HAKUX_DRAW/QUEUE=0, aliases recusados,
      loader nulo, Turnip selecionado sem abrir, tap_start falso, registro
      recusado), fila v2 (observe drop+conta; draw bloqueante sem drop,
      coalescência k_count_runs, watermark wait_decoded nos fences,
      marcadores FLUSH/DROP/CAPTURE/RESTORE com ack e geração), decoder
      pbmode tap (sem pusher/segundo GET, efeitos duplicados desligados),
      memória dois aliases host + resolver (nomeada→contígua→dma_resolve)
      + hash de página 4 KiB XXH3 por epoch (sem proteção de página),
      coerência pbdraw por hash de span, presenter display→readback
      persistente→host_px RGBX8888 (sync converte ou recusa logado, gamma
      identidade nomeada, nonblack/no_front/stale contados), regs leitura
      real PRAMIN/RAMHT + escrita shadow allowlist, executor suprime só
      dispatch caro mantendo anel/GET/semáforo/KickOff/flip/report/DMA/
      save, zpass ALWAYS logado, placa HAKUX só desenhando, trial marker
      Turnip fechado no sucesso + [DRIVER] api=Vulkan(HakuX), seção
      save-state HAKUX opcional (vazia/pulada entre renderizadores),
      hook AvSetDisplayMode, strings PT-BR/EN/FR honestas v25
- [ ] Vulkan (HakuX) v26 (decisão adiada até a memória pronta,
      GPL-3.0-or-later): causa da v25 nomeada — gates rodavam em
      xbox_HostWindowMain antes de xbox_MemoryLayoutInit, aliases
      recusados com contig_is_view=0 do layout não construído e
      recusa cacheada, fallback a sessão inteira (log 2026-12-15
      21:42:18.209 vs layout completo .274); fase 1 só registra a
      seleção (pending, nenhum late backend instalado), fase 2 em
      nv2a_hakux_memory_ready no fim do MemoryLayoutInit decide com o
      layout real e só então instala quem desenha (transplante ou
      Vulkan atual/GLES), aliases com retorno em 3 estados
      (ok/recusado/não-pronto, só sucesso cacheado por geração,
      probe de identidade ram+contig), precondições logadas
      (raw=none late_draws), tap_start com motivo do vendor,
      fallback nunca silencioso (reason= no log, placa com a API
      efetiva, aviso PT-BR persistente no selo sempre visível),
      placa HAKUX só com o transplante registrado desenhando
      (HAKUX? enquanto pendente), watchdog desenhando-sem-imagem
      (240 flips present ok=0: aviso na tela + log com contadores),
      primeira present provada no log (drawing PROVEN), teste host
      replay do layout do log (total_ram=67108864 contig_is_view=0
      pré-init = pending/não-pronto, pós-init = ok; probe memfd
      MAP_SHARED ok, anônimo recusado), strings PT-BR/EN/FR v26,
      NOTICE v26; itens v23/v24/v25 preservados
- [ ] Vulkan (HakuX) v27 (corrida de present + lote, GPL-3.0-or-later):
      leitura do front espera o valor da timeline do slot antes da
      cópia (100 ms, timeout mantém o quadro anterior; contadores
      front_wait/front_wait_timeout no log [GPUHAKUX] de 10 s, junto
      de written/presented/dropped), swap sem fonte válida não
      reserva nem promove slot (validação antes de begin_write,
      contador swap_no_blit), fila tap em lote thread-local de 1024
      (1 lock+signal por lote, flush antes de marker/flip/idle/fence/
      state/present/display-mode e antes do bump de geração do
      DROP/RESTORE; decoder acorda produtores/fences em blocos de
      512 ou ao alcançar o head, só com waiter; contadores
      tap_batches e wait_decoded calls/ms no log de 10 s), hash de
      página com 2 locks por bloco de 1024 páginas (snapshot fora do
      lock, adoção só com gen inalterado; epoch/dirty/open
      inalterados), strings PT-BR/EN/FR v27, NOTICE v27; itens
      v23–v26 preservados
- [ ] Vulkan (HakuX) v28 (quadros escuros restantes, GPL-3.0-or-later):
      landing da GPU adota os bytes como snapshot limpo (epoch 0,
      escrita real do guest depois continua vista; páginas de borda
      parciais invalidadas), dirty responde por hash (landing não é
      escrita do guest; quebra o loop writeback→landing→upload que
      sobrescrevia a imagem pronta a partir da memória 1x/quadro),
      flip apresenta o swap pendente mais novo (drena os antigos),
      presenter segura swap repetido/antigo e quadro preto abrupto
      (até 15 presents, depois aceita transição real; sync/dump
      sempre pega o pixel real), contadores stale_held/black_held/
      black_accepted/mean no present e landed_adopted_pages no host
      do log [GPUHAKUX] de 10 s, strings PT-BR/EN/FR v28, NOTICE
      v28; itens v23–v27 preservados
- [ ] Vulkan (HakuX) v29 (present sincronizado com o flip,
      GPL-3.0-or-later): hle_pb_flipped retorna o swap alvo +
      valor da timeline + draws/clears (CAS drena até o head
      capturado; pend cheio contado), presenter espera limitada
      de 20 ms o FRONT alcançar o alvo (hle_disp_wait_front com
      condvar: broadcast em to_front, note_swap_no_blit com id,
      slot recusado, invalidate/gen; READY/DROPPED/TIMEOUT/
      GEN_CHANGED, DROPPED também por valor da timeline completo
      sem FRONT), FRONT nunca regride na mesma geração (begin_write
      só promove swap<=want e >=front; present de swap antigo
      ignorado; slots PENDING/READY velhos !held liberados ao
      gravar want novo, contados dropped), timeout/dropped/no_pend
      com FRONT no quadro da tela segura SEM readback (skip_copy),
      pré-checagem stale barata antes da cópia, guard v28 mantido
      como rede de segurança, sync nunca segura/espera, hold
      relativo de quadro escuro incompleto (mean<0,75*last_mean,
      last_mean>=32, máx 2 presents, dark_rel_held contado à
      parte), log [GPUHAKUX] 10 s present2(want/no_pend/
      already_front/waited/ready/wait_ms/wait_max/buckets/timeout/
      dropped/gen_wake/skip_copy/pend_dropped/swaps_decoded/
      draws_min/clears_min/mean_min/mean_hist/dark_rel_held/
      rt_up motivos) mantendo contadores atuais, strings
      PT-BR/EN/FR v29, NOTICE v29; itens v23–v28 preservados
- [ ] Vulkan (HakuX) v30 (coerência de buffer dinâmico,
      GPL-3.0-or-later): executor drena o decoder antes de publicar
      DMA_GET=PUT (NV2A_RAW_SYNC_GET, só CAP_DRAW, kill-switch
      RECOMP_HAKUX_GET_DRAIN=0, contadores get_drain calls/ms/timeout
      no log) para o VB dinâmico ser copiado antes de o guest poder
      sobrescrevê-lo (barreira original é proteção de página, ausente
      neste host; log v29 stale 561->7 e black só no loading, resíduo
      era polígono gigante do aliado cruzando a câmera + quadros
      escuros vazando com last_mean 27-31), guarda do presenter com
      stale antes de preto, gates last_mean>=20 e black hold máx. 4
      presents, dark_rel_accepted + evento por swap ev(...) no log,
      landing adota páginas de borda parciais como baseline
      (landed_edge_pages), wait do front fail-closed (value 0/sem
      semáforo segura o quadro anterior), log em duas linhas curtas
      [GPUHAKUX] + [GPUHAKUX2] present2/rt_up/vb/get_drain/ev (a
      linha única v29 tinha 1068 chars e o logger cortava em 1023),
      strings PT-BR/EN/FR v30, NOTICE v30; itens v23-v29 preservados
- [ ] Vulkan (HakuX) v31 (coerência de landing, GPL-3.0-or-later):
      cópia do landing do alvo de renderização na RAM guest +
      adoção limpa serializadas contra os testes de escrita por
      hash (hle_host_mem_land_lock/unlock, contador land_waits no
      log; framebuffer meio aterrissado não hasheia como escrita
      da CPU; sem espera no decoder, que travaria ~1 frame com
      writeback em voo), retry limitado do save state também na
      recusa do interpretador (result=-21/-8, thread em NV2A kick
      wait; espera 50 ms e recaptura até 1,5 s), linha dark-relativa do
      presenter 75% -> 87,5% (resíduo v30 medido no vídeo:
      quadro incompleto sem HUD/arma/neblina a ~82% da luminância
      vizinha em 3,08/4,53 s + faixa superior rasgada em 7,71 s,
      dark_rel_accepted parado em 10 na janela, rt_up sync
      62->73; máx. 2 presents segurados como antes), strings
      PT-BR/EN/FR v31, NOTICE v31; itens v23-v30 preservados
- [ ] v32 (desempenho + save state + placa militar): threads do
      transplante (decoder/render/timeline/pipelines) em todos os
      núcleos permitidos, guest/executor nos núcleos rápidos
      (RECOMP_HAKUX_WIDE_CORES=0 desfaz; máscara no log), shaders
      assíncronos finalmente ligados no transplante pela opção
      existente nos dois níveis, principal e por jogo (antes
      compilava síncrono no gameplay), pré-compilação de pipelines
      como opção própria nos dois níveis (principal e por jogo,
      PT-BR, herdando o global, ligada por padrão,
      RECOMP_GPU_PREBUILD_PIPELINES, log [SHADER] async/prebuild
      global/jogo/efetivo; identidade do título preenchida do
      header XBE antes do tap start -- sem ela o prebuild retornava
      na hora e nenhum registro de pipelines era criado -- e base
      persistente dos caches SPIR-V/pipeline/registro no save dir
      do jogo, antes em /tmp lido a 0 bytes a cada sessão),
      item da fila do decoder 48->16 bytes, landing adota em chunks
      (2 locks/chunk) e test_and_clear solta o lock de landing entre
      chunks de 128 páginas (atomicidade por página preservada),
      instrumentação [GPUHAKUX3] dec busy/idle + picos de espera/
      drain e perf(hash_ms/land_hold_ms/land_wait_ms); save state:
      lift do menu dura o op inteiro incluindo retries (antes
      re-segurava entre tentativas e fotografava o mesmo park point
      interpretado do NV2A kick wait) e retry aceita também -8 com
      "interpreter runs"; placa militar aprovada alcançável: toggle
      "Overlay de desempenho" exporta RECOMP_OVERLAY (antes ninguém
      exportava e só a pílula Java simples aparecia), pílula não
      aparece mais, placa só cabeçalho + MÉDIA/MÍN/API, TODO texto
      amarelo na cor do FPS, cantos arredondados com borda dourada
      acompanhando a curva, ms com vírgula; strings PT-BR/EN/FR v32,
      NOTICE v32; itens v23-v31 preservados
- [ ] v33 (desempenho + save state + placa lisa): identidade do título
      lida da RAM guest em VA 0x10000 via xbox_GetMemoryOffset (v32 lia
      a view contígua no mesmo offset: parse morria no magic,
      prebuild/record mortos no aparelho) com fallback
      xbox_path_title_id e erro/magic no log; semáforo
      (BACK_END_WRITE_SEMAPHORE_RELEASE) e GET_REPORT assíncronos: o
      decoder escreve a palavra/relatório ao alcançar o ponto no
      stream, depois do fence, em vez de o executor bloquear em
      wait_decoded a cada liberação (~11,7 ms/flip no log v32;
      RECOMP_HAKUX_ASYNC_SEM=0 volta ao drain+escrita; marcador de
      geração antiga descartado; contadores async_sem/async_report/
      async_fallback no [GPUHAKUX3]); dirty() consulta o cache de
      epoch como test_and_clear (antes hasheava a página inteira a
      cada query); save state: waits do guest em fatias de 50 ms
      (kernel_sync.c) e o load acorda thread em wait acordável
      (158/159/233/234/235; 230 SignalAndWait excluído — reemitir sinalizaria de novo; 99 delay expira sozinho) até o fim da chamada, só após
      prechecks + backup, registros restaurados do estado ou do
      backup em falha de seção (thread em evento que só outra thread
      guest sinaliza recusava todo load); auto-resume recaptura até
      4x se a cadeia não for resumível naquele instante, validação
      intacta; placa militar com letras LISAS anti-aliased
      (plate_font.h gerado por tools/gen_plate_font.py de Liberation
      Sans Bold OFL, tamanhos exatos), linha MÉDIA/MÍN/API medida e
      desenhada com os mesmos advances (v32 posicionava por byte e
      cortava HAKUX), margem do canto, escala por altura com filtro
      linear nos dois apresentadores, formato/cores/cantos/texto todo
      amarelo aprovados intactos; strings PT-BR/EN/FR v33, NOTICE
      v33; itens v23-v32 preservados
- [ ] v34 (áudio HakuX + save state DISPATCH, GPL-3.0-or-later): saída
      AAudio transplantada do HakuX (apu_aaudio.c/apu_ring.h, out.c
      a6183db: 48 kHz I16 estéreo LOW_LATENCY, callback+ring SPSC,
      callback nunca espera — curto é silêncio contado em short_cb —,
      reopen com dreno em tempo real em troca de rota/falha de abertura
      sem fallback SDL silencioso, pausa lifecycle requestPause/start,
      marcas 512x3 low=768/high=1536, RECOMP_AUDIO_BUF_SAMPLES vira
      frames/callback; RECOMP_AUDIO_OUT=sdl reproduz a saída v33,
      opção PT-BR "Saída de áudio" global e por jogo herdando a
      principal, padrão AAudio (HakuX); contrato xa2_* inteiro nos dois
      backends: submit nunca recusado, queued/underrun/expect_drain,
      clear descarta a timeline, played=submetidas-enfileiradas;
      Windows/XAudio2 e POSIX/SDL intactos, host_audio.c do XMV
      intocado); mixagem HakuX padrão (cada voz uma vez no maior ganho
      de bin, sub-vozes multipass fora do mix direto e destino mistura
      o submix, voz só-no-send audível, estéreo/HRTF como estavam;
      RECOMP_APU_MIXDOWN=routed|sum|two voltam aos modos anteriores,
      reverb I3DL2 nativo só no roteado; opção PT-BR "Mixagem de
      áudio" global e por jogo, padrão HakuX (voz uma vez)); Áudio 3D/
      HRTF mantido e logado efetivo ([AUD] out=/mix=/hrtf=/buf= no
      lançamento e no heartbeat, health2 com vozes/voices3d/
      hrtf_voices); anti-estalo e contadores nos dois backends
      (clip_mix/clip_sw por site, peak_pre, rms, jump_max/jumps/
      jumps_bnd, bin_peak, cb/short_cb/reopens ou driver/rate/buffer
      efetivos do SDL, util da thread de frame; fade-in pós-silêncio
      v17 mantido); fim do flood de vozes (RECOMP_APU_TRACE não é mais
      forçado na build logs, voice-pos/VSTAT atrás de
      RECOMP_APU_VOICE_TRACE, [AUD]/health/[STATE] sempre); save state:
      retry também na recusa DISPATCH_LEVEL (busy_retry até 1,5 s com
      lift mantido, auto-resume consome tentativa em recusa transitória
      com espera 250 ms, attempts= no [STATE]) sem enfraquecer nenhuma
      validação de restore; placa militar lisa mantida (item 5
      resolvido no aparelho 2026-12-18); testes host tests/apu_ring
      (wrap/curto/clear/queued/played/marcas) e apu_mixdown estendido
      (routed/two/hakux, send-only e multipass), apu_health verde;
      strings PT-BR/EN/FR v34, NOTICE v34; itens v23-v33 preservados
