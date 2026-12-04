# ResourceMonitor

ResourceMonitor visar hur datorn arbetar just nu, direkt i Windows aktivitetsfält bredvid klockan. Du kan till exempel se om processorn är hårt belastad, hur mycket utrymme som finns kvar på systemdisken eller hur snabbt en fil laddas ner.

![Mätaren i aktivitetsfältet med värden för CPU, GPU, RAM, systemdisk och nätverk](docs/taskbar.png)

## Vad visar mätaren?

| Fält | I aktivitetsfältet | När du klickar |
| --- | --- | --- |
| **CPU** | Processorbelastning och temperatur när en sensor är tillgänglig | Belastning per kärna och temperatur där den kan läsas |
| **GPU** | Belastning via Windows GPU-räknare eller NVIDIA NVML. Temperatur på NVIDIA | Aktiva appar och belastning. NVIDIA kan även visa videominne, klockfrekvens och fläkt |
| **RAM** | Tillgängligt arbetsminne | Minnesanvändning och vilka appar som använder mest minne |
| **System disk** | Ledigt utrymme på den enhet där Windows är installerat | – |
| **Network** | Nedladdning ▼ och uppladdning ▲ i Mbit/s | Med administratörsbehörighet visas även vilka appar och fjärradresser som står för mest trafik |

Tryck på **Esc** eller klicka utanför en detaljvy för att stänga den. Dra mätaren dit du vill ha den. Den sparar sin position. Högerklicka för att återställa positionen, välja **Start with Windows** eller avsluta appen.

## Kom igång

Hårdvarustödet och autostarten som beskrivs här gäller den kommande versionen 1.4.0. Utgåvesidan visar den senaste signerade versionen.

ResourceMonitor kräver 64-bitars Windows 10 eller 11. På [utgåvesidan](https://github.com/StensioMedia/ResourceMonitor/releases/latest) finns två sätt att köra appen.

- **Installation.** Ladda ner filen som slutar på `-setup.exe` och kör den. I installationsprogrammet kan du välja om mätaren ska starta när du loggar in.
- **Portabel version.** Ladda ner filen som slutar på `-portable.zip`, packa upp hela arkivet i en mapp och starta `ResourceMonitor.exe` därifrån. Om du aktiverar autostart i exempelvis Hämtade filer använder mätaren din Run-post och startar utan UAC-fråga vid inloggning.

Från version 1.3.2 är appen, installationsprogrammet och avinstallationsprogrammet signerade av **Stensiö Media Enterprise AB**. Högerklicka på en exe-fil och välj **Egenskaper → Digitala signaturer** för att kontrollera utgivaren. På utgåvesidan finns även `SHA256SUMS.txt` med filernas kontrollsummor.

## Temperatur och nätverksdetaljer

Den valfria drivrutinen PawnIO kan läsa paket- och kärntemperatur på Intel och pakettemperatur på AMD-familjerna 17h och 19h. Installeraren kontrollerar drivrutinsinstallerns kontrollsumma och utgivare före start. För att läsa sensorerna via PawnIO behöver appen köras som administratör. En installation i en skyddad Program Files-katalog kan använda en schemalagd inloggningsuppgift med förhöjd behörighet. För en portabel kopia kan du välja **Restart as administrator** för den aktuella sessionen. Om LibreHardwareMonitor redan körs kan appen också hämta processortemperaturen därifrån. Ett streck i temperaturfältet betyder att ett mätvärde saknas.

Mätvärdena behandlas lokalt. När nätverksvyn är öppen kan ResourceMonitor slå upp en IP-adress via datorns DNS-server för att visa ett värdnamn. Nätverkshastigheten i aktivitetsfältet fungerar även med vanlig användarbehörighet.

## Licens och källkod

ResourceMonitor ges ut under [MIT-licensen](LICENSE). Typsnitt och PawnIO-modulerna har [egna licenser](THIRD_PARTY_NOTICES.md). Bygginstruktioner och tekniska detaljer finns i den [engelska README-filen](README.md#build).
