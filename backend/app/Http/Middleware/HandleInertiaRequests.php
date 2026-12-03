<?php

namespace App\Http\Middleware;

use Illuminate\Http\Request;
use Inertia\Inertia;
use Inertia\Middleware;

class HandleInertiaRequests extends Middleware
{
    /**
     * The root template that is loaded on the first page visit.
     *
     * @var string
     */
    protected $rootView = 'app';

    /**
     * Determine the current asset version.
     */
    public function version(Request $request): ?string
    {
        return parent::version($request);
    }

    /**
     * Define the props that are shared by default.
     *
     * @return array<string, mixed>
     */
    public function share(Request $request): array
    {
        return [
            ...parent::share($request),
            'auth' => Inertia::always(fn () => [
                'user' => $request->user(),
            ]),
            'flash' => [
                'success' => fn () => $request->hasSession() ? $request->session()->get('success') : null,
                'error' => fn () => $request->hasSession() ? $request->session()->get('error') : null,
                'warning' => fn () => $request->hasSession() ? $request->session()->get('warning') : null,
                'info' => fn () => $request->hasSession() ? $request->session()->get('info') : null,
                'id' => fn () => ($request->hasSession() && (
                    $request->session()->has('success') ||
                    $request->session()->has('error') ||
                    $request->session()->has('warning') ||
                    $request->session()->has('info')
                )) ? uniqid('', true) : null,
            ],
        ];
    }
}
