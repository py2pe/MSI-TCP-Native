# MSI-TCP-Native

Servidor TCP nativo para receptores **Mirics MSi2500 / MSi001** (incluindo receptores genéricos MSI.SDR azuis), usando [libmirisdr-6](https://github.com/BertoldVdb/libmirisdr-6) diretamente, sem executar `miri_sdr` como subprocesso.

> **v0.2.0-beta — projeto experimental.** Testado pelo operador em Linux com três MSI.SDR simultâneos e WebSDR classic `20140718.1716-64`, com waterfalls funcionando em 512 e 1024 kS/s. Não foi demonstrada ausência completa de perdas de amostras, nem validada a instalação limpa em máquinas independentes. Teste primeiro sem interromper uma instalação em produção.

## Principais funções

- Compatibilidade básica com `rtl_tcp` para o WebSDR classic: cabeçalho `RTL0`, sintonia (comando 0x01), seleção de taxa (0x02).
- Uma instância por SDR, escutando **somente em 127.0.0.1**.
- 2.048.000 amostras complexas/s por USB, com `ISOC`, formato `504_S8` e Zero IF.
- Saída complexa I/Q unsigned de 8 bits: **512.000** ou **1.024.000 amostras/s**, usando FIR de 63 coeficientes e decimação 4:1 ou 2:1.
- Frequência inicial, ganho total e largura de filtro analógico configuráveis.
- Estatísticas de captura, fila interna, bytes descartados e perdas USB.
- A captura USB começa apenas depois da conexão TCP.

**Limitações:** AGC não implementado; comandos de ganho do protocolo `rtl_tcp` são ignorados; não há suporte geral a todos os comandos, formatos, modos IF ou taxas do `libmirisdr-6`. O ganho é manual. As opções da linha de comando do `miri_sdr` não estão automaticamente disponíveis neste aplicativo.

## Requisitos

- Debian 12/13 ou Ubuntu recente, arquitetura x86_64 (ou outra arquitetura Linux compatível, ainda não validada).
- Receptor baseado em MSi2500/MSi001 acessível por USB.
- Ferramentas: `gcc`, `cmake`, `git`, `pkg-config`, headers `libusb-1.0` e bibliotecas de desenvolvimento do sistema.
- Acesso à internet durante a primeira instalação para obter `libmirisdr-6`.
- WebSDR (opcional) para usar o modo de recepção de estações remotas.

## Instalação do zero

**1.** Clone este repositório depois de publicá-lo no GitHub (substitua `<usuario>` pela conta proprietária):

```bash
git clone https://github.com/py2pe/MSI-TCP-Native.git
cd MSI-TCP-Native
```

**2.** Execute o instalador (como root ou com sudo):

```bash
sudo bash scripts/install.sh
```

Ele instala dependências de compilação via `apt`, clona o upstream oficial para `/opt/msi-sdr/src/libmirisdr-6`, compila a biblioteca em `/opt/msi-sdr/runtime` e compila este programa em `/opt/msi-sdr/bin/msi_tcp_native_v02`.

Ele **não** inicia serviços, interrompe receptores, altera `websdr.cfg`, grava EEPROM ou altera o driver SDRplay. Configurações existentes em `/etc/msi-tcp/` são preservadas.

Para instalar também o template de serviço, **sem ativá-lo**:

```bash
sudo bash scripts/install.sh --with-systemd
```

A versão atual do upstream pode mudar. Para maior reprodutibilidade, fixe um commit/tag conhecido com `LIBMIRISDR_REF=<commit-ou-tag> sudo -E bash scripts/install.sh`. O checkout do upstream instalado pode ser conferido com `git -C /opt/msi-sdr/src/libmirisdr-6 rev-parse HEAD`.

**3.** Confira o executável e a biblioteca:

```bash
/opt/msi-sdr/bin/msi_tcp_native_v02 -h
ldd /opt/msi-sdr/bin/msi_tcp_native_v02 | grep -E 'miri|not found'
lsusb -d 1df7:2500
```

O executável deve carregar `libmirisdr.so.5` do diretório isolado `/opt/msi-sdr/runtime/lib`.

## Exemplo de uso com três receptores

**Não execute os comandos abaixo enquanto outro programa já estiver controlando o mesmo SDR**, inclusive `miri_sdr`, `rsp_tcp`, `msi_tcp_v2` ou outra instância nativa.

Em três terminais, um para cada receptor:

```bash
# 40 metros — 7,150 MHz, 512 kS/s
/opt/msi-sdr/bin/msi_tcp_native_v02 -d 0 -p 1231 -f 7150000  -s 512000  -g 6.0 -w 1536000

# 11 metros — 27,400 MHz, 1024 kS/s
/opt/msi-sdr/bin/msi_tcp_native_v02 -d 1 -p 1232 -f 27400000 -s 1024000 -g 6.0 -w 1536000

# 10 metros — 28,250 MHz, 512 kS/s
/opt/msi-sdr/bin/msi_tcp_native_v02 -d 2 -p 1233 -f 28250000 -s 512000  -g 6.0 -w 1536000
```

Em `-g`, a escala acompanha o utilitário original: `6.0` solicita **60 dB**. `-f` usa **Hz**, enquanto `centerfreq` do WebSDR classic no exemplo usa **kHz**. A opção `-s` configura a taxa **de saída TCP**; a captura USB continua fixa em 2,048 MS/s.

A associação entre índice `-d` e conector físico pode mudar após reconectar os dispositivos. Evite deduzir índices apenas pelo número de série: receptores genéricos podem ter seriais duplicados.

## Configuração WebSDR classic

Insira as bandas do arquivo [`docs/websdr-example.cfg`](docs/websdr-example.cfg) no seu `websdr.cfg` e adapte a antena, o ganho visual e os demais parâmetros à sua instalação.

O `gain -15` da configuração WebSDR **não controla o ganho de RF** do MSI.SDR. Esse ganho é solicitado pelo parâmetro `-g` do programa nativo.

Inicie os servidores TCP antes do WebSDR. Os servidores só abrem o dispositivo USB após a conexão do cliente TCP.

## Serviços systemd (opcional)

Após `sudo bash scripts/install.sh --with-systemd`, verifique `/etc/msi-tcp/{40m,11m,10m}.conf` e os índices SDR. Para iniciar um serviço manualmente:

```bash
sudo systemctl start msi-tcp@40m
sudo systemctl status msi-tcp@40m
journalctl -u msi-tcp@40m -f
```

Quando os testes estiverem concluídos e não houver outro software ocupando os dispositivos:

```bash
sudo systemctl enable msi-tcp@40m msi-tcp@11m msi-tcp@10m
```

A ativação acima **não inicia os serviços imediatamente**; para iniciá-los sem reboot, use `systemctl start`. Este template inicial roda como root para evitar falhas de permissão USB durante os primeiros testes. Em produção, recomenda-se configurar usuário dedicado e regras `udev` compatíveis.

O template utiliza o caminho padrão `/opt/msi-sdr`; se alterar `PREFIX` durante a instalação, adapte o arquivo `systemd/msi-tcp@.service` antes de usá-lo.

## Diagnóstico

```bash
pgrep -af 'msi_tcp_native|miri_sdr|rsp_tcp'
ss -lntp | grep -E '1231|1232|1233'
journalctl -u msi-tcp@40m -n 50 --no-pager
```

Nos logs, acompanhe `PRIMEIRO BUFFER USB`, `PRIMEIRO BLOCO IQ`, `TX=`, `queue=`, `drops_queue=` e `usb_lost=`. **Um waterfall visível não prova que não existam descartes.** Veja [docs/TROUBLESHOOTING.md](docs/TROUBLESHOOTING.md).

## Segurança e hardware

- Escuta apenas em `127.0.0.1`; não publica o fluxo I/Q diretamente na internet.
- Não grava nem apaga EEPROM.
- O `libmirisdr-6` pode carregar seu firmware `msi2500-pps` na RAM dos receptores; uma reinicialização USB não garante restaurar o estado do firmware original.
- Não altere módulos do kernel ou serviços SDR existentes sem verificar eventuais conflitos.

## Estrutura

```text
src/msi_tcp_native.c         Servidor TCP nativo, versão 0.2
scripts/install.sh           Instalação isolada Debian/Ubuntu
config/40m.conf              Exemplo 40 metros
config/11m.conf              Exemplo 11 metros
config/10m.conf              Exemplo 10 metros
systemd/msi-tcp@.service     Serviço opcional
.github/workflows/build.yml  Compilação CI sem hardware
 docs/                        Exemplo WebSDR e diagnóstico
```

## Créditos e licença

Desenvolvido para interoperabilidade de receptores MSI.SDR com WebSDR. Utiliza a API pública do [BertoldVdb/libmirisdr-6](https://github.com/BertoldVdb/libmirisdr-6), projeto independente de Mirics e SDRplay. **Não redistribuímos o código-fonte da biblioteca ou o firmware:** o instalador obtém a biblioteca do repositório original.

Código deste repositório disponibilizado sob **GNU GPL v2 ou posterior**; consulte [`LICENSE`](LICENSE). A biblioteca de terceiros permanece sob sua própria licença e atribuições.