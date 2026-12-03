<?php

use Illuminate\Database\Migrations\Migration;
use Illuminate\Database\Schema\Blueprint;
use Illuminate\Support\Facades\Schema;

return new class extends Migration
{
    public function up(): void
    {
        if (! Schema::hasIndex('leituras', 'leituras_registrado_em_index')) {
            Schema::table('leituras', function (Blueprint $table) {
                $table->index('registrado_em', 'leituras_registrado_em_index');
            });
        }
    }

    public function down(): void
    {
        if (Schema::hasIndex('leituras', 'leituras_registrado_em_index')) {
            Schema::table('leituras', function (Blueprint $table) {
                $table->dropIndex('leituras_registrado_em_index');
            });
        }
    }
};
