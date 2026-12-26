# Dinamičko balansiranje opterećenja

**Projektna dokumentacija za IKP projekat 13**

**GitHub repozitorijum** IKP_Tim13  
**Datum** Decembar 2026.

| Ime i prezime | Broj indeksa |
| --- | --- |
| Milan Žilić | PR 43/2023 |
| Mladen Topuzović | PR 133/2023 |

## 1. Uvod

Zadatak 13 predviđa servis za dinamičko balansiranje zahteva za generisanje i preuzimanje slika. Sistem čine klijent User, centralni LoadBalancer i jedan ili više procesa Worker. LoadBalancer prima zahteve na TCP portu 5059. Generisanje dodeljuje slobodnom Worker-u, a preuzimanje dodeljuje Worker-u koji čuva traženu sliku. Pikseli se čuvaju kao bajtovi sa vrednostima od 0 do 9. [1]

Cilj je da više klijenata može da koristi servis istovremeno, da zahtev za preuzimanje sačeka svog vlasnika kada je on zauzet i da klijent dobije jasan status kada se zahtev ne može izvršiti.

## 2. Dizajn

Implementacija je napisana u C++ u Visual Studio 2022 za Windows. User, LoadBalancer i Worker su zasebni konzolni procesi. Statička biblioteka Common sadrži definicije i serijalizaciju poruka, Winsock pomoćne funkcije i sopstvene strukture podataka. Ispitana konfiguracija koristi lokalnu adresu 127.0.0.1.

```mermaid
flowchart TD
    UR["User (UR)"]
    WR["Worker (WR₁ … WRₙ)"]
    subgraph LB["LoadBalancer (LB), TCP 5059"]
        IN["Nit klijentske veze"]
        REQ["Redovi zahteva"]
        TS["TS — raspoređivanje"]
        WL["Nit veze Worker-a"]
        POOL["ThreadPool — prijem rezultata"]
        OUT["Red odgovora"]
        TSP["TSP — slanje odgovora"]
        IN -.-> REQ
        REQ -.-> TS
        TS -. dodela posla .-> WL
        POOL -.-> OUT
        OUT -.-> TSP
    end
    UR -->|Zahtev| IN
    IN -->|Rezultat logovanja| UR
    WL -->|Dodela| WR
    WR -->|Registracija i odjava| WL
    WR -->|Rezultat| POOL
    TSP -->|Slika ili status| UR
```

*Slika 1. Tok poruka i poslova u implementaciji. Pune strelice označavaju TCP poruke. Isprekidane strelice označavaju pristup redovima ili dodeljenom poslu unutar LB-a.*

### Prijava, generisanje i preuzimanje

User otvara TCP vezu, šalje Login i čeka LoginResponse. Posle uspešne prijave ista veza se koristi za generisanje i preuzimanje. U ispitanoj verziji prijava koristi demonstracioni nalog demo / demo. Obrada prijave i prijem zahteva izvršavaju se u niti klijentske veze. Odgovor na prijavu šalje ta ista nit.

Worker se pri pokretanju registruje numeričkim ID-em i zadržava TCP vezu dok prima poslove. Zahtev za generisanje sadrži ID slike, širinu i visinu. Nit TS rezervisanom poslu bira slobodnog Worker-a. Nit njegove veze šalje AssignGenerate, a Worker generiše matricu i čuva je u svojoj memoriji. Kada LB primi uspešan rezultat, evidentira konkretnu Worker konekciju kao vlasnika slike.

Za preuzimanje User šalje samo ID slike. LB pronalazi vlasnika i stavlja posao u njegov red. TS ga dodeljuje kada se vlasnik oslobodi, dok drugi slobodni Worker može da obrađuje generisanje. Worker vraća sačuvane dimenzije i piksele. Jedinstveni ID zahteva povezuje odgovor sa zahtevom na klijentskoj vezi.

### Prijem rezultata i slanje odgovora

Nit Worker konekcije predaje čitanje odgovora jednoj od četiri niti u ThreadPool-u. Dok ta nit prima rezultat, nit konekcije čeka kraj čitanja. Time jedan prijem u datom trenutku koristi isti socket. Nit iz ThreadPool-a proverava tip poruke i identifikatore, ažurira evidenciju i stavlja zadatak slanja u red odgovora. TSP je jedina nit koja izvršava zadatke iz tog reda i šalje ImageResponse klijentu.

### TCP protokol i životni ciklus

Poruka počinje zaglavljem od 32 bajta. Ono sadrži oznaku i verziju protokola, tip poruke, ID zahteva, ID entiteta, dimenzije, status i dužinu sadržaja. Celobrojna polja su u mrežnom redosledu bajtova. Za poruke sa slikom zaglavlje prati niz piksela. Funkcije za slanje i prijem ponavljaju mrežne pozive dok ne prenesu celu poruku ili utvrde prekid. Ograničenje sadržaja slike je 16 MiB.

LB pri odjavi ili prekidu veze uklanja Worker-a iz registra. Preuzimanje koje je već čekalo tog vlasnika završava se statusom WorkerUnavailable. Kasniji zahtev za njegovu sliku dobija NotFound. Pri gašenju na Ctrl+C LB prekida prijem novih veza, zatvara aktivne veze i čeka da se obrada i niti završe.

## 3. Strukture podataka

Ključni redovi i tabele implementirani su u Common biblioteci. Standardna biblioteka C++ koristi se za sinhronizaciju, upravljanje životnim vekom i rad sa nitima.

| Struktura | Šta sadrži i zašto je izabrana |
| --- | --- |
| `FifoQueue<T>` | Sopstvena jednostruko povezana lista sa pokazivačima na početak i kraj. Umetanje na kraj i vađenje sa početka imaju složenost O(1). Koristi se za generisanje, preuzimanje po vlasniku i zadatke prijema i slanja. |
| `IdTable<T>` | Sopstvena heš tabela za numeričke ID-jeve. Kolizije se rešavaju ulančavanjem, a niz se proširuje kada broj elemenata dostigne broj pregrada. Pristup po ID-u je u proseku O(1) pri dobroj raspodeli ključeva. |
| Registar i lista Worker-a | Tabela povezuje ID Worker-a sa stanjem njegove konekcije. Povezana lista omogućava TS-u da obiđe registrovane Worker-e. Stanje sadrži spremnost, zauzetost, dodeljen posao i red preuzimanja. |
| Tabela vlasnika slika | Povezuje ID slike sa rezervacijom tokom generisanja ili sa konkretnom Worker konekcijom nakon uspeha. Slaba referenca omogućava prepoznavanje ugašene veze i nakon ponovne prijave sa istim ID-em. |
| Skladište slike u Worker-u | IdTable povezuje ID sa širinom, visinom i kontinuiranim nizom bajtova. Piksel u redu r i koloni c nalazi se na indeksu r × širina + c, uz numerisanje od nule. Kontinuiran raspored olakšava slanje sadržaja preko TCP-a. |

### Sinhronizacija i raspoređivanje

Zajednički mutex štiti registar, evidenciju vlasništva i redove zahteva. Uslovna promenljiva budi TS kada stigne posao ili se promeni dostupnost Worker-a. Svakom slobodnom Worker-u TS najpre traži preuzimanje sa njegovog reda, pa posao iz zajedničkog reda generisanja. Nit veze uzima samo dodeljeni posao. Tako preuzimanje za jednog zauzetog Worker-a ne zaustavlja rad ostalih.

Svaki red ThreadPool-a i TSP-a ima zasebnu sinhronizaciju. Klijentska nit čeka potvrdu završetka slanja pre čitanja sledećeg zahteva, čime održava klijentski socket otvorenim dok ga TSP koristi.

## 4. Rezultati testiranja

### Funkcionalni scenariji

Završna provera je ponovljena na grani main nakon zajedničkog Rebuild Solution. Za direktnu proveru korišćena su tri izvršna programa. Za preciznu kontrolu zauzetosti Worker-a i trenutka prekida korišćene su PowerShell skripte koje simuliraju učesnike i razmenjuju poruke po istom TCP protokolu. [3]

| Scenario | Zabeleženi rezultat |
| --- | --- |
| Prijava i rad sa slikom | Ispravna lozinka je prihvaćena, a pogrešna odbijena. Generisanje i preuzimanje slike 17 vratili su istu matricu 4 × 3. Nepostojeći ID 99 vratio je NotFound (3). |
| Zauzet vlasnik | Zahtev je sačekao Worker 42, dok je Worker 43 obradio drugi posao. Po završetku svog posla Worker 42 vratio je iste piksele. |
| Prekid veze vlasnika | Zahtev koji je čekao dobio je WorkerUnavailable (5). Novi zahtev za istu sliku dobio je NotFound (3). |
| Gašenje LB-a | Na Ctrl+C zatvorene su veze aktivnog klijenta, klijenta koji čeka i Worker-a. LB je ispisao LoadBalancer stopped i ponovo se uspešno pokrenuo na portu 5059. |

### Mali i veliki test opterećenja

Oba testa su izvedena u Debug x64, sa četiri klijentske TCP veze, dva stvarna Worker procesa i slikama 8 × 8. Skripta je u svakoj turi slala zahtev preko svake veze pre čitanja odgovora. Merila je vreme posle prijave, uključujući slanje, prijem slike i proveru tipa, identifikatora, dimenzija i vrednosti svih piksela.

| Test | Poslato | Provereno | Vreme (s) | Zahteva/s |
| --- | ---: | ---: | ---: | ---: |
| Mali | 24 | 24 | 1,289 | 18,62 |
| Veliki | 10.000 | 10.000 | 549,282 | 18,21 |

### Profilisanje LoadBalancer-a

U konfiguraciji Release x64, Visual Studio CPU Usage snimao je LoadBalancer dok je skripta preko četiri klijentske veze slala zahteve ka dva Worker-a. Provereno je svih 500 od 500 odgovora za 27,216 s, odnosno 18,37 zahteva/s. Dijagnostička sesija trajala je 3 min 41 s i obuhvatala je period pre i posle merenog rada.

Dva najzastupljenija unosa iz modula ws2_32.dll zajedno čine 48,24% prikazanih CPU uzoraka. Adrese u izveštaju nisu razrešene do naziva funkcija. Grafikon prikazuje nisko opterećenje u odnosu na ukupni kapacitet procesora. Profil CPU-a ne meri ukupno vreme koje su niti provele čekajući na mreži, pa iz njega nije moguće utvrditi uzrok ukupnog trajanja testa.

### Stres test 1 — Više istovremenih klijentskih veza

Skripta [Test-IkpConcurrency.ps1](../tests/Test-IkpConcurrency.ps1) slala je zahteve za generisanje slika 8 × 8 u konfiguraciji Release x64 sa dva Worker-a. Svaka tura slala je do jednog zahteva po vezi pre čitanja odgovora. Procesi su ponovo pokrenuti između serija. Vreme je mereno posle prijave i uključuje proveru svakog odgovora i svih piksela.

| Serija | Klijentske veze | Poslato | Provereno | Vreme (s) | Zahteva/s |
| --- | ---: | ---: | ---: | ---: | ---: |
| Kratka provera | 4 | 24 | 24 | 1,269 | 18,91 |
| Puna serija | 4 | 1.000 | 1.000 | 53,545 | 18,68 |
| Puna serija | 16 | 1.000 | 1.000 | 53,629 | 18,65 |
| Puna serija uz PerfView | 16 | 1.000 | 1.000 | 54,051 | 18,50 |

Povećanje sa 4 na 16 klijentskih veza u ovoj postavci nije primetno promenilo propusnost. To je rezultat za konkretno opterećenje sa dva Worker-a i slanjem u turama. U zasebnom ponavljanju sa PerfView-om snimljen je ETW trag i analiziran prikaz **Thread Time Stacks** filtriran na LoadBalancer. Za dve pregledane niti zabeleženo je 719 ms i 685 ms CPU vremena tokom prikazanog intervala od oko 58,7 s. Prikaz je beležio i intervale čekanja, a dostupni simboli nisu omogućili identifikaciju konkretne funkcije za svako čekanje. [4]

### Stres test 2 — Ponovljene konekcije i resursi

Skripta [Test-IkpResources.ps1](../tests/Test-IkpResources.ps1) generisala je dve slike 8 × 8 i sačuvala njihove očekivane piksele. Posle zagrevanja od 20 sesija izvršeno je pet ciklusa po 100 sesija. U svakoj sesiji klijent je otvorio TCP vezu, prijavio se, preuzeo jednu od te dve slike, proverio piksele i zatvorio vezu. Skladište slika je ostalo fiksno tokom merenih ciklusa. Potvrđeno je svih 500 preuzimanja.

PowerShell je posle zagrevanja i po završetku svakog ciklusa zabeležio broj otvorenih handle-ova i privatnu memoriju svih procesa. U osnovnom izvođenju, bez aktivnog profilera, rezultati su bili:

| Proces | Handle-ovi u svih šest merenja | Privatna memorija posle zagrevanja (B) | Privatna memorija posle 500 sesija (B) |
| --- | ---: | ---: | ---: |
| LoadBalancer | 91 | 1.073.152 | 1.073.152 |
| Worker, PID 8856 | 69 | 770.048 | 675.840 |
| Worker, PID 20640 | 69 | 774.144 | 675.840 |

U zasebnom ponavljanju istog scenarija analiziran je nativni heap LoadBalancer-a pomoću **Visual Studio Memory Usage**. Početna tačka je snimak #2, posle zagrevanja, a završna tačka je snimak #3, posle svih 500 sesija.

| Merenje heap-a LB-a | Snimak #2 | Snimak #3 | Razlika |
| --- | ---: | ---: | ---: |
| Broj alokacija | 513 | 503 | −10 |
| Veličina heap-a | 132,13 KB | 128,74 KB | −3,39 KB |

U profilisanom ponavljanju LB je imao 83 handle-a, a svaki Worker 69, bez promene između šest merenja. U ovom scenariju nije uočen rast heap-a LB-a niti broja otvorenih handle-ova kod tri procesa. Nalaz se odnosi na posmatrano opterećenje i interval merenja. [4]

## 5. Zaključak

Provereni su dinamička dodela poslova, čuvanje slike kod Worker-a koji ju je napravio, čekanje zauzetog vlasnika i gašenje sa aktivnim i čekajućim zahtevom. U velikom testu obrađeni su svi zahtevi i potvrđen je sadržaj svake slike.

U dva Debug testa brzina je bila slična, 18,62 i 18,21 zahteva/s. To opisuje konkretno opterećenje sa četiri veze, dva Worker-a i malim slikama. Release profil je zasebno merenje sa profilerom i drugačijom konfiguracijom, pa iz ove tri brojke ne možemo izdvojiti uticaj build konfiguracije ili odrediti maksimalnu propusnost.

Dve serije sa 1.000 zahteva pokazale su sličnu propusnost pri 4 i 16 klijentskih veza. Test ponovljenih konekcija pokazao je stabilan broj handle-ova i manji završni heap LB-a nakon 500 proverenih sesija.

## 6. Potencijalna unapređenja

Smanjiti vreme od dodele do slanja posla. Nit Worker konekcije proverava dostupnost dodeljenog posla u petlji sa intervalom do 100 ms. Signalizacija niti pri dodeli mogla bi da smanji čekanje i nepotrebne provere. Efekat bi trebalo izmeriti pod istim brojem klijenata, Worker-a i zahteva.

Izmeriti skaliranje sa različitim brojem klijenata, Worker-a i niti za prijem rezultata. Pored propusnosti, korisno je beležiti raspodelu vremena odgovora i trajanje čekanja na slobodnog vlasnika. To bi pokazalo pri kom opterećenju treba menjati veličinu ThreadPool-a ili način dodele posla.

Uvesti automatsko uklanjanje zastarelih zapisa vlasništva i ograničenje memorije za skladište slika. Worker trenutno čuva generisane slike u memoriji do gašenja, pa obim skladišta zavisi od broja i dimenzija slika.

Proširiti provere stabilnosti resursa dužim ciklusima i većim fiksnim skupom slika. Dopunska analiza može uključiti UMDH izveštaj razlike heap alokacija i pregled tipova otvorenih handle-ova u WinDbg-u.

### Izvori i evidencija

[1] Projekti2026ST-13, zadatak 13 „Load Balancing”, str. 1.

[2] Kriterijumi bodovanja odbrane projekta po stavkama i smernice „Format dokumentacije”, dostavljene uz zadatak.

[3] PowerShell ispisi funkcionalnih i opterećujućih testova i Visual Studio CPU Usage izveštaj, decembar 2026.

[4] PowerShell ispisi dva stres testa, CSV merenja resursa, PerfView Thread Time Stacks i Visual Studio Memory Usage snimci, decembar 2026.
