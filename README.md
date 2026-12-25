# SpiderFix

![Versão](https://img.shields.io/github/v/release/mkvxd/spiderfix?label=vers%C3%A3o&color=2ea44f)
![Sistemas](https://img.shields.io/badge/sistemas-Windows%20%7C%20Linux-0078D4)

[Read in English](README_EN.md)

O Marvel's Spider-Man 2 para PC exige uma placa com DirectX 12 feature level 12_1. A RX 580 para no 12_0, e o jogo se recusa a abrir nela. Fiz o SpiderFix para resolver isso.

É um arquivo só, a `d3d12.dll`, que você copia para a pasta do jogo. Funciona no Windows e no Linux com Proton. Para remover, basta apagar o arquivo.

## Instalação no Windows

1. Baixe a `d3d12.dll` na [página da última versão](https://github.com/mkvxd/spiderfix/releases/latest).
2. Com o jogo fechado, copie o arquivo para a pasta onde está o `Spider-Man2.exe`.
3. Abra o jogo normalmente.

Se a pasta já tiver uma `d3d12.dll` de outro mod, como o OptiScaler ou o ReShade, guarde essa cópia em outro lugar antes. Só dá para usar uma das duas.

## Instalação no Linux

Copie a `d3d12.dll` para a pasta do jogo, como no Windows. Depois abra as propriedades do jogo na Steam e cole esta linha nas opções de inicialização:

```
WINEDLLOVERRIDES="d3d12=n,b" %command%
```

Ela manda o Proton dar preferência à DLL que está na pasta do jogo.

Se você usava `VKD3D_FEATURE_LEVEL=12_1` para conseguir abrir o jogo, tire essa opção. Com ela a placa se apresenta como 12_1, e o SpiderFix se desliga quando encontra uma placa 12_1.

## Como saber se funcionou

Abra o jogo e procure o `spiderfix.log` na mesma pasta da DLL. As correções estão ativas se ele tiver esta mensagem:

```
D3D12CreateDevice liberado pelo proxy
```

Se aparecer `GPU nativa 12_1+: bypass, fix ignorado`, a DLL entendeu que a placa já suporta 12_1 e não fez nada. Numa RX 580 com Linux, isso quer dizer que o `VKD3D_FEATURE_LEVEL` ainda está nas opções de inicialização.

Várias linhas com `retry without PS` são normais. Cada uma é um shader que a placa recusou e a DLL contornou.

## Se der problema

**O jogo fecha sozinho no carregamento, no Windows.** No caso que testei, era falta de memória virtual. O jogo chega a reservar de 15 a 17 GB, e num PC com 16 GB de RAM o arquivo de paginação automático pode não dar conta. Para aumentar:

1. Execute `sysdm.cpl` e vá em **Avançado > Desempenho > Configurações > Avançado > Memória virtual > Alterar**.
2. Desmarque o gerenciamento automático.
3. No disco `C:`, use 16384 MB como tamanho inicial e 32768 MB como máximo.
4. Reinicie o PC.

**O jogo não abre depois que a DLL foi copiada.** Veja se há na pasta outro mod que intercepta o DirectX, como uma `dxgi.dll`. Carregadores de mods que usam `winmm.dll` não atrapalham.

**A tela de carregamento trava.** Se nada mais resolver, renomeie o `cache.pso` para `cache.pso.disabled` na pasta do jogo e em `%APPDATA%\Insomniac Games\Marvel's Spider-Man 2`. O carregamento seguinte demora mais, porque o jogo compila os shaders de novo.

**Um efeito visual aparece incompleto.** É o preço de contornar os shaders recusados. A explicação está em [Como funciona](#como-funciona).

**O `spiderfix.log` não foi criado.** Ou o jogo não carregou a DLL, ou a pasta não permite gravação, ou a variável `SPIDERFIX_LOG=0` está definida.

Se continuar, abra uma [issue](https://github.com/mkvxd/spiderfix/issues) e anexe o `spiderfix.log`.

## Em quais placas funciona

| Jogo | Loja | Placa | Sistema | Resultado |
|---|---|---|---|---|
| 2.810.0.0 | Steam | RX 580 2048SP | Windows 10/11, AMD Software: Adrenalin Edition 26.12.1 | ✅ |
| 2.810.0.0 | Steam | RX 580 2048SP | Linux, Mesa 26.3.3 (RADV), proton-cachyos-slr 11.0.20261204 | ✅ |

Só testei na RX 580. As outras Radeon RX 400 e RX 500 também são 12_0, então são as próximas candidatas. Se você testar em alguma, conte o resultado numa issue.

Placas abaixo de 12_0, como as Radeon HD 7000, R7 250 e R9 270/280, não funcionam. Quem já tem uma placa 12_1 não precisa do SpiderFix. No Windows, o sistema precisa ser o 10 ou o 11 de 64 bits.

## Como funciona

Quando o jogo pede um device 12_1, a DLL pergunta ao driver se a placa chega lá. Se chegar, ela sai do caminho. Se não, cria o device em 12_0 e dá essa mesma resposta quando o jogo consulta o suporte a 12_1. Os outros recursos da placa são informados como são: se a DLL inventasse um, o jogo tentaria usá-lo e travaria.

Depois vêm os shaders. A RX 580 não tem ROV (rasterizer ordered views), e o driver recusa os pipelines de profundidade cujo pixel shader depende disso. Se esse erro chegar ao jogo, ele trava com `0x887A0006`. Por isso a DLL refaz o pipeline sem o pixel shader. O jogo segue, mas perde o que aquele shader escreveria, e daí pode sair um efeito incompleto. Nos meus testes, todos os shaders recusados usavam ROV: 85 no Windows e 48 no Linux.

O jogo também mostra um aviso de placa incompatível. A DLL dispensa esse aviso nos três primeiros minutos, mas deixa passar mensagens de crash, de device removido e de falta de memória.

As demais funções do DirectX vão direto para a `d3d12.dll` do sistema.

Há duas variáveis de ambiente, e nenhuma é necessária para jogar. `SPIDERFIX_LOG=0` desliga o log. `SPIDERFIX_FORCE=1` aplica as correções até em placas 12_1 e só serve para diagnóstico. Quando o log passa de 512 KB, ele vira `spiderfix.log.old` e um novo começa.

## Antivírus e segurança

A DLL não acessa a rede, e o único arquivo que ela grava é o log. Mesmo assim, alguns antivírus acusam falso positivo, porque ela não é assinada e altera a tabela de importação do jogo para dispensar o aviso.

Antes de criar uma exclusão, confira se o arquivo é o original:

```powershell
Get-FileHash .\d3d12.dll -Algorithm SHA256
gh attestation verify d3d12.dll --repo mkvxd/spiderfix
```

O hash precisa ser igual ao do `SHA256SUMS.txt` publicado junto com a versão. O segundo comando exige o GitHub CLI e confirma que o arquivo saiu do build deste repositório. Se for criar a exclusão, limite-a à pasta do jogo.

## Compilar

Você precisa do Visual Studio 2022 ou mais novo (o Build Tools também serve) com a carga de trabalho **Desenvolvimento para desktop com C++**, que inclui o MSVC x64 e o SDK do Windows 11. Num PowerShell x64:

```powershell
.\scripts\build_spider_proxy.ps1   # gera release\d3d12.dll
.\tests\proxy_test.ps1             # testes unitários, não precisa de GPU
.\tests\smoke_test.ps1             # carrega a DLL e cria um device real
.\tests\stubs_test.ps1             # testa o repasse das funções e o log
```

O mesmo código gera sempre o mesmo binário, desde que a versão do compilador seja a mesma.

## Licença

[MIT](LICENSE). Este é um projeto de fã, sem vínculo com Insomniac, Nixxes, Sony ou AMD.
