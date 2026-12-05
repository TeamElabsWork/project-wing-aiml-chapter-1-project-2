from aerosentinel.storage.repository import PostgresRepository


def test_close_is_safe_without_a_connection():
    repo = PostgresRepository("postgresql://invalid:invalid@localhost:1/none")
    repo.close()
    repo.close()