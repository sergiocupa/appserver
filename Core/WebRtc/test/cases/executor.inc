// Grupo Executor: prova que a infraestrutura de teste acusa o que deve (etapa 0.5).
// Formato de toda lista: CASE(Grupo, Nome, funcao). Lida pelo registry.cpp (Gerenciador de
// Testes do VS), pelo executor.c (linha de comando, Linux, ARM) e pelo CMake (CTest).
CASE(Executor, PassingCasePasses,      test_executor_caso_that_passes)
CASE(Executor, FailureIsReported,          test_executor_failure_e_flagged)
CASE(Executor, LeakIsReported,      test_executor_leak_e_flagged)
CASE(Executor, LeakedObjectIsNamed,   test_executor_object_leaked_e_nominated)
CASE(Executor, ObjectOutsidePoolShows, test_executor_object_outside_of_pool_appears)
CASE(Executor, ExtraDestroyShows,  test_executor_destruido_a_mais_appears)
CASE(Executor, SkippedShowsAsSkipped, test_executor_skipped_appears)
