import sys

import pytest
from aerosentinel.perception import train_yolo


@pytest.mark.parametrize(("epoch", "resume", "message"), [
    (None, True, "nothing to continue"), (-1, True, "is finished"), (3, False, "add --resume"),
])
def test_an_existing_detector_is_neither_replaced_nor_wrongly_continued(tmp_path, monkeypatch, capsys, epoch, resume, message):
    torch = pytest.importorskip("torch")
    if epoch is not None:
        (tmp_path / "weights").mkdir()
        torch.save({"epoch": epoch}, tmp_path / "weights" / "last.pt")
    monkeypatch.setattr(sys, "argv", ["train_yolo", "--data", "x.yaml", "--output", str(tmp_path), *(["--resume"] if resume else [])])
    with pytest.raises(SystemExit):
        train_yolo.main()
    assert message in capsys.readouterr().err
