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
