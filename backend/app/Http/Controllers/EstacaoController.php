<?php

namespace App\Http\Controllers;

use App\Models\Estacao;
use App\Models\AlertaDisparado;
use App\Models\Leitura;
use App\Services\SerieMetricaService;
use Illuminate\Http\RedirectResponse;
use Illuminate\Http\Request;
use Illuminate\Support\Facades\Cache;
use Illuminate\Support\Str;
use Inertia\Inertia;
use Inertia\Response;

class EstacaoController extends Controller
{
    public function __construct(private SerieMetricaService $servico) {}
    public function show(Estacao $estacao, Request $request): Response
    {
        $metrica = $request->string('metrica', 'itgu')->toString();
        $periodo = $request->string('periodo', 'dia')->toString();
        $dataReferencia = $this->servico->resolverDataReferencia($request->string('data')->toString());

        return Inertia::render('Estacoes/Detalhe', [
            'estacao' => fn () => $estacao,
            'ultimaLeitura' => fn () => $estacao->leituras()->latest('registrado_em')->first(),
            'minMax' => fn () => $this->servico->minMaxMultiplasMetricas($estacao->id, [
                'temperatura_ar', 'umidade_ar', 'itgu', 'itu', 'luminosidade',
                'indice_uv', 'co2_ppm', 'tvoc_ppb', 'aqi', 'temp_globo_negro',
            ], now()),
            'serieMetrica' => fn () => $this->servico->serieMetricaPorPeriodo($estacao->id, $metrica, $periodo, $dataReferencia),
            'metricasDisponiveis' => SerieMetricaService::METRICAS_PERMITIDAS,
            'metricaSelecionada' => $metrica,
            'periodosDisponiveis' => SerieMetricaService::PERIODOS_PERMITIDOS,
            'periodoSelecionado' => $periodo,
            'dataReferencia' => $dataReferencia->toDateString(),
            'navegacaoPeriodo' => fn () => $this->servico->infoNavegacaoPeriodo($periodo, $dataReferencia),
            'alertasRecentes' => fn () => AlertaDisparado::with('alertaConfig')
                ->whereHas('alertaConfig', fn ($q) => $q->where('estacao_id', $estacao->id))
                ->latest()
                ->limit(10)
                ->get()
                ->map(fn ($alerta) => [
                    'id' => $alerta->id,
                    'parametro' => $alerta->alertaConfig->parametro ?? 'N/A',
                    'operador' => $alerta->alertaConfig->operador ?? null,
                    'valor_lido' => $alerta->valor_lido,
                    'valor_limite' => $alerta->alertaConfig->valor_limite ?? null,
                    'resolvido' => $alerta->resolvido,
                    'created_at' => $alerta->created_at,
                ]),
        ]);
    }

    public function index(): Response
    {
        $contagens = Cache::remember('estacoes_leituras_count', 60, fn () => Leitura::query()
            ->toBase()
            ->selectRaw('estacao_id, COUNT(*) as total')
            ->groupBy('estacao_id')
            ->pluck('total', 'estacao_id')
            ->all()
        );

        $estacoes = Estacao::orderBy('nome')
            ->get()
            ->map(function (Estacao $estacao) use ($contagens) {
                $estacao->setAttribute('leituras_count', (int) ($contagens[$estacao->id] ?? 0));

                return $estacao;
            });

        return Inertia::render('Estacoes/Index', [
            'estacoes' => $estacoes,
        ]);
    }

    public function create(): Response
    {
        return Inertia::render('Estacoes/Create');
    }

    public function store(Request $request): RedirectResponse
    {
        $dados = $request->validate([
            'nome' => 'required|string|max:255',
            'localizacao' => 'nullable|string|max:255',
            'latitude' => 'nullable|numeric|between:-90,90',
            'longitude' => 'nullable|numeric|between:-180,180',
            'ativo' => 'boolean',
        ]);

        $dados['token_api'] = Str::random(32);

        Estacao::create($dados);

        return redirect()->route('estacoes.index')
            ->with('success', 'Estação criada com sucesso.');
    }

    public function edit(Estacao $estacao): Response
    {
        return Inertia::render('Estacoes/Edit', [
            'estacao' => [
                ...$estacao->toArray(),
                'token_api' => $estacao->token_api, // acesso explícito, ignora $hidden
            ],
        ]);
    }

    public function update(Request $request, Estacao $estacao): RedirectResponse
    {
        $dados = $request->validate([
            'nome' => 'required|string|max:255',
            'localizacao' => 'nullable|string|max:255',
            'latitude' => 'nullable|numeric|between:-90,90',
            'longitude' => 'nullable|numeric|between:-180,180',
            'ativo' => 'boolean',
        ]);

        $estacao->update($dados);

        return redirect()->route('estacoes.index')
            ->with('success', 'Estação atualizada com sucesso.');
    }

    public function destroy(Estacao $estacao): RedirectResponse
    {
        $estacao->delete();

        return redirect()->route('estacoes.index')
            ->with('success', 'Estação removida com sucesso.');
    }

    public function regenerarToken(Estacao $estacao): RedirectResponse
    {
        $estacao->update(['token_api' => Str::random(32)]);

        return redirect()->route('estacoes.edit', $estacao)
            ->with('success', 'Token regenerado com sucesso.');
    }
}